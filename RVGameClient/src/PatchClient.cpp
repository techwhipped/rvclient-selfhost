// PatchClient.cpp â€” minimal Client.dll for the PATCHED exe.
//
// The shipping exe's backend URL literal (VA 0x144344D98) is already patched to
// L"http://127.0.0.1:9977", so this DLL does NOT redirect any traffic.
// Voice/chat/bridge are now carried here too (Voice.cpp + TextChat.cpp +
// PatchBridge.cpp - the leaner native-first replacement for the full client's
// Bridge.cpp). â€” no
// Cozmo::Init hook, no WinHTTP hooks, no launcher bridge, no voice, no UI
// injection. It only supplies the pieces the patched exe genuinely cannot do
// itself (see RVGameClient/FullClient.md Â§5):
//
//   1. Trigger IGCozmoCommonAccounts::AuthenticateGuestAsync â€” the exe contains
//      the UFunction but has ZERO native callers for it (the login screen that
//      used to invoke it is gone).
//   2. Cozmo::IsAuthenticated() -> true â€” the OSS title-storage path
//      (FIGCozmoOnlineTitleFile::EnumerateFiles) gates every request on this
//      Cozmo.dll export; guest auth through the UFunction does not flip it.
//   3. Cozmo::GetServerTime() -> fixed Season-2 timestamp â€” with no live server
//      clock fetch, callers see epoch and every season DateRange check fails.
//   4. exe leaf GetLocalCozmoId (RVA 0x13cb5e0) -> real cozmo_id â€” every native
//      local-id read (playerdata upload, recent players, party leader name)
//      funnels through the SHEIK OSS identity, which guest auth never touches.
//   5. Register the game's own native party callbacks (exe+0xC3C010 populates
//      Cozmo.dll+0x42B088) so /party socket pushes reach USheikPartyManager.
//   6. Publish the local player's name via USheikPartyManager::
//      UpdatePlayerAttributeData so outgoing party frames aren't empty.
//   7. EOS_Lobby_CreateLobby -> deferred EOS_InvalidUser â€” the startup
//      Task_CreateParty calls it; a real SDK with no platform handle leaves
//      the callback pending forever, which is what made a solo client look
//      "in a group" (GN-00-1 blocks Solos) and rendered the in-game party
//      HUD. Failing it properly keeps the client un-partied until a real
//      invite-driven party forms (proven in the full client's CozmoBypass).
//   8. ProcessEvent hook -> swallow DoLogoutError(PD-012: System=2,
//      CallCode=1, ErrorCode=2). The rep system's post-parse guarded upload
//      fires on EVERY frontend entry before remote player data exists, so
//      quitting a match always logged the player out to SheikEntry with the
//      "Unable to Read Game Data" (TS-11-1) popup. Swallowing keeps the
//      frontend (proven in the full client's SaveTracer).
//
// Binary-specific constants verified against RumbleverseClient-Win64-Shipping.exe
// SHA256 6640E4D87D7D936048C7A1E3FE9F5787480FE365051501F4D2447B1A6B32C32A.
// The URL patch does not move any of these offsets.
//
// Build: RVGameClientPatch.vcxproj -> x64\Patch\Client.dll
// Deploy: copy over <game>\Rumbleverse\Binaries\Win64\Client.dll
//         (dxgi.dll proxy loads DLL1=Client.dll per cnfg).
#include "pch.h"
namespace WineSockFix { void InstallHostOverride(); }   // WineSockFix.cpp
#include "Logger.h"
#include "Version.h"   // RVClient::kVersion - logged at startup, so it is kept in the binary
#include "Voice.h"
#include "TextChat.h"
#include "VoiceControls.h"
#include "Bridge.h"
#include "DiscordPresence.h"
#include "CrashGuard.h"
#include "CustomMatch.h"   // the custom match lifecycle, rebuilt as one module
#include <tlhelp32.h>      // the dev free-watch enumerates this process's threads
#include "ShutdownGuard.h"
#include "Notice.h"
#include "ClientConfig.h"   // the matchmaking region list for the Playground queue bar
#include "SpectatorHud.h"
#include "LevelDump.h"   // dev-only: inactive unless RVLevelDump.flag is next to the exe
// The merged contributor modules (Servers tab, stats overlay, tab shortcuts). They were off from
// 2026-10-24, when the frontend's top nav went dead with them; contributor PR #72 fixed that and
// they are back on since 2026-10-27, tested in game together with the Servers tab lag fix.
// 0 builds the client without them again - nothing else has to change.
#define RVCLIENT_WITH_CONTRIB_MODULES 1

#if RVCLIENT_WITH_CONTRIB_MODULES
#include "CommunityTab.h"   // frontend Servers tab
#include "ServerProbe.h"    // HasGlobalIpv6 (IPv6 travel)
#include "StatsOverlay.h"   // Settings > Game display options and HUD readout
#include "Weather.h"        // weather zones the server picks per match (RVSPEC|W|)
#include "WorldStorm.h"     // lightning strikes the server picks during a thunderstorm (RVSPEC|L|)
#include "RingHud.h"        // the ring timer after a bot takeover (RVSPEC|G|)
#include "FrontendTabFix.h" // tab shortcuts after the options menu closes
#endif
#include <MinHook.h>
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#include <DbgHelp.h>
#include <Xinput.h>   // the replay's controller keys (a replay has no player to drive the pad)
#pragma comment(lib, "dbghelp.lib")

using namespace CG;

// ---------------------------------------------------------------------------
// Logging â€” one-shot startup lines only; flush each (no hot path here).
// ---------------------------------------------------------------------------
static void Say(const std::string& msg)
{
	RVLog::Line("PATCH", msg);
	RVLog::Flush();
}

// ---------------------------------------------------------------------------
// IPv6 travel (2026-11-23). The engine ships with net.DisableIPv6=1, which throws away every IPv6 address. Set
// to 0 the game opens an IPv6 AND an IPv4 socket per connection and joins either (tested end to end on a
// dual-stack server), so it is only done on a PC that has a global IPv6 address - the backend may then hand out
// a server's IPv6 address. If an IPv6 join fails, the rest of the session stays on IPv4 (the next ping report
// tells the backend), so the player's re-queue works.
// ---------------------------------------------------------------------------
#if RVCLIENT_WITH_CONTRIB_MODULES
static bool PatchExecuteConsoleCmd(const wchar_t* Cmd);   // defined further down
static ULONGLONG s_V6JoinAt = 0;   // an IPv6 join is under way (JoinFoundMatchmakingServer to "[v6]:port")
static ULONGLONG s_V4JoinWithV6At = 0;   // an IPv4 join while game IPv6 is on (the dual-stack case - see below)
// Game thread, from the world tick once a world exists (the cvar is global; set once).
static void Ipv6SetupOnce()
{
	static bool s_Done = false;
	if (s_Done) return;
	s_Done = true;
	if (!RV::ServerProbe::HasGlobalIpv6()) { Say("IPV6 no global IPv6 address on this PC - IPv4 only"); return; }
	const bool ok = PatchExecuteConsoleCmd(L"net.DisableIPv6 0");
	if (ok) CommunityTab::SetGameIpv6(true);
	Say(std::string("IPV6 this PC has a global IPv6 address - ") +
		(ok ? "game IPv6 on (net.DisableIPv6 0), matchmaking may use a server's IPv6 address"
			: "could not set net.DisableIPv6, staying on IPv4"));
}
#endif

// ---------------------------------------------------------------------------
// Guest name resolution: -RVGuestName= cmdline, then the PC name, then the
// Windows username, then a per-instance random name. Same-machine
// multi-client tests must pass -RVGuestName= explicitly - without it every
// instance resolves to the same COMPUTERNAME account.
// ---------------------------------------------------------------------------
static std::wstring ReadCommandLineOption(const wchar_t* key)
{
	const wchar_t* cmd = GetCommandLineW();
	if (!cmd) return {};
	const std::wstring line(cmd);
	const std::wstring needle = std::wstring(key) + L"=";
	size_t at = line.find(needle);
	if (at == std::wstring::npos) return {};
	at += needle.size();
	if (at < line.size() && line[at] == L'"')
	{
		const size_t end = line.find(L'"', ++at);
		return end == std::wstring::npos ? std::wstring() : line.substr(at, end - at);
	}
	const size_t end = line.find_first_of(L" \t", at);
	return line.substr(at, end == std::wstring::npos ? std::wstring::npos : end - at);
}

// Test-only command-line switches (self-tests, probes, the controller-for-jump-master hook, the dev console):
// they exist only in a test build (msbuild -p:RVTestBuild=true defines RV_TEST_BUILD). A release Client.dll
// ignores them, so a player adding one to the game's command line gets nothing (owner 2026-10-30: none of our
// debug stuff in a release).
static const wchar_t* TestArg(const wchar_t* name)
{
	(void)name;
	return nullptr;
}

static bool NativeDiagnosticsEnabled()
{
	static const bool enabled = [] {
		if (ReadCommandLineOption(L"-RVNativeDiagnostics") == L"1") return true;
		wchar_t buf[8] = {};
		const DWORD n = GetEnvironmentVariableW(L"RVPATCH_DIAG", buf, 8);
		return n > 0 && n < 8 && buf[0] == L'1';
	}();
	return enabled;
}

// -RVGuestName64=<base64 of the UTF-8 name> (launchers from 2026-10-30): carries ANY name exactly - quotes,
// ? and #, emoji, every script. The quoted -RVGuestName= is still sent for older Client.dll; a name with a "
// in it could not travel that way and signed in as a different account (owner 2026-10-30, name audit).
static std::wstring DecodeGuestName64(const std::wstring& b64)
{
	auto val = [](wchar_t c) -> int {
		if (c >= L'A' && c <= L'Z') return c - L'A';
		if (c >= L'a' && c <= L'z') return c - L'a' + 26;
		if (c >= L'0' && c <= L'9') return c - L'0' + 52;
		if (c == L'+' || c == L'-') return 62;
		if (c == L'/' || c == L'_') return 63;
		return -1;
	};
	std::string bytes;
	unsigned int acc = 0;
	int bits = 0;
	for (wchar_t c : b64)
	{
		if (c == L'=') break;
		const int v = val(c);
		if (v < 0) return {};
		acc = (acc << 6) | (unsigned)v;
		bits += 6;
		if (bits >= 8) { bits -= 8; bytes += (char)((acc >> bits) & 0xFF); }
	}
	if (bytes.empty() || bytes.size() > 256) return {};
	const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), (int)bytes.size(), nullptr, 0);
	if (n <= 0) return {};
	std::wstring w((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), (int)bytes.size(), &w[0], n);
	for (wchar_t c : w) if (c < 0x20) return {};   // no control characters in a name
	return w.size() <= 64 ? w : std::wstring();
}

static std::wstring ResolveGuestName()
{
	std::wstring name = DecodeGuestName64(ReadCommandLineOption(L"-RVGuestName64"));
	if (name.empty()) name = ReadCommandLineOption(L"-RVGuestName");
	if (name.empty())
	{
		// Standalone installs launch with no args: the PC name gives each
		// player a stable, identifiable backend account across launches.
		wchar_t buf[64] = {};
		if (GetEnvironmentVariableW(L"COMPUTERNAME", buf,
			static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]))) > 0 && buf[0])
			name = buf;
	}
	if (name.empty())
	{
		// Drop-in fallback: the Windows username gives each player a stable
		// backend account across launches without needing any launch args.
		wchar_t buf[64] = {};
		if (GetEnvironmentVariableW(L"USERNAME", buf,
			static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]))) > 0 && buf[0])
			name = buf;
	}
	if (name.empty())
	{
		// Random per-process fallback: PID + a random suffix keeps two
		// same-machine instances on separate backend accounts.
		name = L"Player" + std::to_wstring(GetCurrentProcessId()) +
			L"-" + std::to_wstring(GetTickCount64() % 100000);
	}
	return name;
}

// Single cached resolution shared by auth, attribute publish and the
// UpdatePlayerAttributeData param rewrite â€” one guest name per process.
const std::wstring& ResolvedGuestName()
{
	static const std::wstring name = ResolveGuestName();
	return name;
}

// The guest name as the join URL's ?Name= carries it: the engine splits options at '?' and starts the URL
// portal at '#', so those two travel as their full-width forms (U+FF1F / U+FF03) - the backend compares names
// in NFKC, where they are the same name. Everything else (spaces, every script, emoji) goes as it is.
static const std::wstring& UrlSafeGuestName()
{
	static const std::wstring name = [] {
		std::wstring n = ResolvedGuestName();
		for (wchar_t& c : n) { if (c == L'?') c = 0xFF1F; else if (c == L'#') c = 0xFF03; }
		return n;
	}();
	return name;
}

// ---------------------------------------------------------------------------
// Login key: proves this PC owns its backend account. Guest names are public
// (usually the PC name), so the backend binds each account to the key sent
// with its first login and refuses logins without it afterwards. The key rides
// on the auth name as "<name>#rvk:<key>"; the backend strips it and every name
// the game shows comes back clean in the auth response.
//   -RVLoginKey=<key>  the launcher's account token (proves a launcher account)
//   otherwise          %ProgramData%\RVClient\login.key, created on first run
//                      (machine-wide: the default account is the PC name, so
//                      every Windows user on this PC shares it).
// ---------------------------------------------------------------------------
static bool IsLoginKeyChar(wchar_t c)
{
	return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'-' || c == L'_';
}

static bool IsValidLoginKey(const std::wstring& k)
{
	if (k.size() < 16 || k.size() > 128) return false;
	for (wchar_t c : k) if (!IsLoginKeyChar(c)) return false;
	return true;
}

static std::wstring ResolveLoginKey()
{
	std::wstring key = ReadCommandLineOption(L"-RVLoginKey");
	if (IsValidLoginKey(key)) return key;

	wchar_t base[MAX_PATH] = {};
	if (!GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH) || !base[0] ||
		(!CreateDirectoryW((std::wstring(base) + L"\\RVClient").c_str(), nullptr) &&
			GetLastError() != ERROR_ALREADY_EXISTS))
	{
		if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH) || !base[0]) return L"";
		CreateDirectoryW((std::wstring(base) + L"\\RVClient").c_str(), nullptr);
	}
	const std::wstring path = std::wstring(base) + L"\\RVClient\\login.key";

	for (int attempt = 0; attempt < 5; ++attempt)
	{
		HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
		if (h != INVALID_HANDLE_VALUE)
		{
			char buf[129] = {};
			DWORD rd = 0;
			ReadFile(h, buf, 128, &rd, nullptr);
			CloseHandle(h);
			std::wstring stored;
			for (DWORD i = 0; i < rd && IsLoginKeyChar((wchar_t)(unsigned char)buf[i]); ++i) stored += (wchar_t)(unsigned char)buf[i];
			if (IsValidLoginKey(stored)) return stored;
			// Another process created it and is still writing - give it a moment.
			if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) { Sleep(50); continue; }
		}

		// First run: 128 random bits as hex. CREATE_NEW so two game processes
		// starting together cannot overwrite each other's key.
		unsigned char rnd[16] = {};
		if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, rnd, sizeof(rnd), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return L"";
		static const char hex[] = "0123456789abcdef";
		std::string fresh;
		for (unsigned char b : rnd) { fresh += hex[b >> 4]; fresh += hex[b & 15]; }
		h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE)
		{
			if (GetLastError() == ERROR_FILE_EXISTS) { Sleep(50); continue; }   // lost the race: read theirs
			return L"";
		}
		DWORD wr = 0;
		const BOOL written = WriteFile(h, fresh.data(), (DWORD)fresh.size(), &wr, nullptr);
		CloseHandle(h);
		if (!written || wr != fresh.size()) { DeleteFileW(path.c_str()); return L""; }
		return std::wstring(fresh.begin(), fresh.end());
	}
	return L"";
}

static std::wstring PerBackendKey(const std::wstring& key);   // below BackendBaseUrl
static const std::wstring& ResolvedLoginKey()
{
	static const std::wstring key = PerBackendKey(ResolveLoginKey());
	return key;
}

// Launcher account token, handed over by the launcher in the environment (not
// the command line - the launcher logs its launch arguments and other processes
// can read them). It proves the account on any network and links this PC's
// device key to it, so later launches without the launcher (PLAY_RVCLIENT.bat)
// still get in. Empty when the game was not started by a signed-in launcher.
const std::wstring& ResolvedLauncherToken()
{
	static const std::wstring token = [] {
		wchar_t buf[160] = {};
		const DWORD n = GetEnvironmentVariableW(L"RVCLIENT_LOGIN_TOKEN", buf, 160);
		const std::wstring t = (n > 0 && n < 160) ? std::wstring(buf, n) : std::wstring();
		return IsValidLoginKey(t) ? t : std::wstring();
	}();
	return token;
}

// Name sent to authenticate-guest: "<name>#rvk:<device key>[#rvt:<launcher
// token>]", or the bare name when neither exists (the backend then treats it as
// a legacy client).
static std::wstring GuestAuthName(const std::wstring& name)
{
	std::wstring out = name;
	const std::wstring& key = ResolvedLoginKey();
	if (!key.empty()) out += L"#rvk:" + key;
	const std::wstring& token = ResolvedLauncherToken();
	if (!token.empty()) out += L"#rvt:" + token;
	return out;
}

// ---------------------------------------------------------------------------
// Backend base URL: -RVCozmoUrl= wins (localhost testing); otherwise the VPS
// backend. Shared by the exe literal rewrite and the friends fetch worker.
// ---------------------------------------------------------------------------
static const std::wstring& BackendBaseUrl()
{
	static const std::wstring url = [] {
		std::wstring u = ReadCommandLineOption(L"-RVCozmoUrl");
		if (u.empty()) u = L"http://127.0.0.1:9977";   // self-host build: your own backend (the launcher passes -RVCozmoUrl)
		return u;
	}();
	return url;
}

// Self-host build: this PC's key is never sent as it is. Each backend gets HMAC-SHA256(key, backend host) instead,
// so no backend can learn the key another backend knows this PC by.
static std::wstring PerBackendKey(const std::wstring& key)
{
	if (key.empty()) return key;
	std::wstring host = BackendBaseUrl();
	const size_t s = host.find(L"://");
	if (s != std::wstring::npos) host = host.substr(s + 3);
	const size_t e = host.find_first_of(L"/?#");
	if (e != std::wstring::npos) host = host.substr(0, e);
	for (wchar_t& c : host) c = (wchar_t)towlower(c);
	const std::string k(key.begin(), key.end()), h(host.begin(), host.end());
	BCRYPT_ALG_HANDLE alg = nullptr;
	unsigned char mac[32] = {};
	bool ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG));
	if (ok) ok = BCRYPT_SUCCESS(BCryptHash(alg, (PUCHAR)k.data(), (ULONG)k.size(), (PUCHAR)h.data(), (ULONG)h.size(), mac, sizeof(mac)));
	if (alg) BCryptCloseAlgorithmProvider(alg, 0);
	if (!ok) return L"";
	static const wchar_t hex[] = L"0123456789abcdef";
	std::wstring out;
	for (unsigned char b : mac) { out += hex[b >> 4]; out += hex[b & 15]; }
	return out;
}

// The patched exe carries its backend base URL as a wide literal at
// exe+0x4344D98 (read when Cozmo init builds the REST/socket endpoints; the
// preauth response then echoes the same host for every later call). The slot
// has 72 bytes before the next string — fits up to 35 wchars + NUL. Rewrite
// it in memory at dll load so the same Client.dll works against the VPS
// backend with zero args, while -RVCozmoUrl=http://127.0.0.1:9977 still
// redirects to a local backend for testing.
// POD-only SEH leaf (C2712): returns 0 patched, <0 skip/fault code.
static int PatchBackendUrlLiteralLeaf(wchar_t* lit, const wchar_t* url, size_t len)
{
	__try
	{
		if (wcsncmp(lit, L"http", 4) != 0) return -1;
		DWORD oldProtect = 0;
		if (!VirtualProtect(lit, 72, PAGE_READWRITE, &oldProtect)) return -2;
		wmemset(lit, 0, 36);
		wmemcpy(lit, url, len);
		DWORD tmp = 0;
		VirtualProtect(lit, 72, oldProtect, &tmp);
		return 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -3; }
}

// The literal is NOT what the game reads at runtime. Two CRT static
// initialisers (FUN_1406b4950 / FUN_1406b4aa0) copy it into global FStrings
// (RVA 0x56654F0 and 0x5665510) at PROCESS START - before any mod DLL loads -
// and Cozmo init (FUN_1413d1740) reads those. On an exe whose FILE was already
// patched that is fine; on a STOCK exe the globals still hold
// https://prod-api.beefcozmo.net (dead), so the frontend never authenticates
// and every lobby panel spins forever. Rewrite the globals' contents in place:
// FString {Data, Num, Max}; the stock value reserved 31 wchars, our URL fits,
// so no allocation (no allocator mismatch) is ever needed.
// POD-only SEH leaf. Returns 1 rewritten, 0 already current, <0 skip/fault.
static int PatchBackendUrlGlobalLeaf(uint8_t* fs, const wchar_t* url, int32_t len)
{
	__try
	{
		wchar_t*& data = *reinterpret_cast<wchar_t**>(fs);
		int32_t& num = *reinterpret_cast<int32_t*>(fs + 8);
		const int32_t max = *reinterpret_cast<int32_t*>(fs + 12);
		if (!data || num <= 0 || num > max || max > 256) return -1;   // not an FString we recognise
		if (wcsncmp(data, L"http", 4) != 0) return -2;
		// Compare the TEXT, not Num: a global copied from the (padded) literal slot
		// can carry a larger Num while already holding exactly our URL.
		if (wcsncmp(data, url, len) == 0 && data[len] == L'\0') return 0;
		if (len + 1 > max) return -3;                                // would need a realloc
		wmemcpy(data, url, len);
		data[len] = L'\0';
		num = len + 1;
		return 1;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -99; }
}

// Copies the global FString's current text (for the log). POD-only SEH leaf.
static int ReadBackendUrlGlobalLeaf(uint8_t* fs, wchar_t* out, int32_t cap)
{
	__try
	{
		const wchar_t* data = *reinterpret_cast<wchar_t**>(fs);
		const int32_t num = *reinterpret_cast<int32_t*>(fs + 8);
		const int32_t max = *reinterpret_cast<int32_t*>(fs + 12);
		if (!data || num <= 0 || num > max || max > 256) { out[0] = 0; return -1; }
		const int32_t n = (num - 1 < cap - 1) ? num - 1 : cap - 1;
		wmemcpy(out, data, n);
		out[n] = 0;
		return n;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; return -99; }
}

static const uint32_t kBackendUrlGlobals[] = { 0x56654F0u, 0x5665510u };

// Retry for a race at startup. The game's CRT initialisers copy the backend URL
// literal into these globals; if our DLL gets there FIRST the globals are still
// empty (-1). Normally that is fine - we already patched the literal, so the
// initialisers copy OUR URL in. But if they copy the stock (dead) URL instead -
// "the old backend beats us" - the lobby never authenticates. So when the first
// attempt found a global empty, watch it for up to 30s: rewrite the moment an
// old URL appears, stop as soon as ours is there. Every outcome is logged.
static DWORD WINAPI BackendUrlGlobalsRetryThread(LPVOID)
{
	const std::wstring url = BackendBaseUrl();
	auto* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
	if (!exe) return 0;
	const ULONGLONG start = GetTickCount64();
	bool done[2] = { false, false };
	while (!(done[0] && done[1]) && GetTickCount64() - start < 30000)
	{
		for (int i = 0; i < 2; ++i)
		{
			if (done[i]) continue;
			uint8_t* fs = exe + kBackendUrlGlobals[i];
			wchar_t before[260];
			if (ReadBackendUrlGlobalLeaf(fs, before, 260) < 0) continue;   // still empty
			const int r = PatchBackendUrlGlobalLeaf(fs, url.c_str(), static_cast<int32_t>(url.size()));
			const std::wstring was(before);
			char buf[400];
			snprintf(buf, sizeof(buf), "Backend URL global exe+0x%X retry after %llums: %s (%d) was '%s'",
				kBackendUrlGlobals[i], GetTickCount64() - start,
				r == 1 ? "OLD BACKEND BEAT US - rewritten to ours" :
				r == 0 ? "already current (our URL was copied in)" : "left as-is",
				r, std::string(was.begin(), was.end()).c_str());
			Say(buf);
			done[i] = true;
		}
		Sleep(5);
	}
	for (int i = 0; i < 2; ++i)
		if (!done[i])
		{
			char buf[128];
			snprintf(buf, sizeof(buf), "Backend URL global exe+0x%X retry failed: still empty after 30s",
				kBackendUrlGlobals[i]);
			Say(buf);
		}
	return 0;
}

static void StartBackendUrlGlobalsRetry()
{
	if (HANDLE t = CreateThread(nullptr, 0, BackendUrlGlobalsRetryThread, nullptr, 0, nullptr))
		CloseHandle(t);
	else
		Say("Backend URL globals retry thread failed to start");
}

static void PatchBackendUrlGlobals(const std::wstring& url)
{
	auto* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
	if (!exe) return;
	bool anyEmpty = false;
	for (const uint32_t rva : kBackendUrlGlobals)
	{
		const int r = PatchBackendUrlGlobalLeaf(exe + rva, url.c_str(),
			static_cast<int32_t>(url.size()));
		char buf[96];
		snprintf(buf, sizeof(buf), "Backend URL global exe+0x%X: %s (%d)", rva,
			r == 1 ? "rewritten" : r == 0 ? "already current" : "left as-is", r);
		Say(buf);
		if (r == -1) anyEmpty = true;
	}
	if (anyEmpty) StartBackendUrlGlobalsRetry();
}

static void PatchBackendUrlLiteral()
{
	const std::wstring& url = BackendBaseUrl();
	if (url.size() > 35)
	{
		Say("RVCozmoUrl too long for exe URL slot; leaving stock value");
		return;
	}
	auto* exe = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
	if (!exe) return;
	// TEST ONLY (-RVTestUrlRace=1): leave the literal stock AND skip the first
	// globals pass, so the game copies the dead official URL into the globals -
	// "the old backend beats us" on purpose - and ONLY the retry thread can fix it.
	// Proves the retry alone rescues the lobby.
	if (TestArg(L"-RVTestUrlRace=1"))
	{
		Say("TEST -RVTestUrlRace=1: literal left STOCK, first pass skipped - only the retry can fix the dead backend");
		StartBackendUrlGlobalsRetry();
		return;
	}
	const int r = PatchBackendUrlLiteralLeaf(
		reinterpret_cast<wchar_t*>(exe + 0x4344D98), url.c_str(), url.size());
	if (r == 0) Say("Backend URL literal -> " + std::string(url.begin(), url.end()));
	else if (r == -1) Say("Backend URL literal not found at exe+0x4344D98; leaving stock value");
	else Say("Backend URL literal patch failed, code=" + std::to_string(r));
	// The globals are what the game actually reads (see PatchBackendUrlGlobals).
	PatchBackendUrlGlobals(url);
}

// ---------------------------------------------------------------------------
// Cozmo.dll leaf hooks (installed once Cozmo.dll is loaded).
// ---------------------------------------------------------------------------
static std::atomic<bool> g_GuestAuthDone{ false };

template <typename T> static T* FindLiveObject();

static void NameKickFunctionsOnce(); // defined below

static bool Hook_IsAuthenticated()
{
	// Always true: the OSS gates title storage / early frontend tasks on this.
	// the backend tolerates pre-auth calls (401s retry), and this unblocks the
	// frontend before the async guest auth lands.
	return true;
}

static double Hook_GetServerTime()
{
	// 2022-10-15T00:00:00Z â€” inside Season 2's range so IsTodayWithinActiveSeason
	// resolves for season/battle-pass UI (mirrors the full client's value).
	return 1665792000.0;
}

// The game's Task_CreateParty emits create_party on the /party socket right
// after connect â€” live capture (backend_live.log 2026-09-19) shows it firing
// ~1s after the namespace opens WITHOUT EOS_Lobby_CreateLobby ever being
// called. Ghidra trace (exe 6640E4D8): CreateTeamPartyIfNotRunning ->
// dispatcher FUN_141305c80 flags [1,0,0,0,0] -> Task_CreateParty Cozmo stage.
// Retail semantics: every logged-in player OWNS a 1-member Cozmo "team party"
// (self as leader) â€” HasCozmoParty()==true for solo is retail-normal; the
// teammate HUD and GN-00-1 gate on member count >1 / config TeamSize, not on
// party existence. Blanket-rejecting here also broke invite-driven creation
// (ConsumePendingInvites/InviteToCozmoParty_Internal run the same dispatcher),
// so we pass through and log. GN-00-1 was actually caused by the backend
// configs missing GameProperty "teams"="solo" (IsMatchConfigForTeams classed
// every config as a team config).
typedef bool (*FnCozmoCreateParty)(unsigned int, void*, void*, void*);
static FnCozmoCreateParty g_OrigCozmoCreateParty = nullptr;
static bool Hook_CozmoCreateParty(unsigned int a, void* b, void* c, void* d)
{
	Say("Cozmo::Party::CreateParty called -> pass-through (retail 1-member party)");
	return g_OrigCozmoCreateParty ? g_OrigCozmoCreateParty(a, b, c, d) : false;
}

static void TryRebindStaleParty(); // defined near DumpPartyState
// Until this tick: a member just left / was kicked, so the party repair runs at once (no 8 s wait, no 15 s
// cooldown) and the Play button is told the moment this player leads their party again. Set by party-drive.
static std::atomic<ULONGLONG> g_PartyFastUntil{ 0 };
static void TryArmInviteEvents();  // defined near DumpPartyState
static void TryConsumeStuckInvite();  // defined near TryArmInviteEvents
static int NativeLeavePartyLeaf(USheikPartyManager* pm); // defined near TryRebindStaleParty
static bool CozmoNotInPartyLeaf(); // resolves s_CozIsIn; defined near ResolveCozmoPartyFns

// ---- Mode list fetched off the game thread (sign-in freeze, 2026-11-21) ----------------------------
// The game's RefreshMatchmakingConfigsList (exe 0x143A410 -> 0xC3D780) calls Cozmo.dll's
// GameClient::ListMatchmakingConfigurations - a BLOCKING HTTP request to the backend - on the game
// thread. Our early post-auth refresh (KickDownloadsInner) therefore froze the menu for one backend
// round trip: 0.1-0.5 s normally, 1.1-2.1 s on a slow reply ("KickDownloadsTick held the game thread";
// all of it between the PE/UIWATCH lines of that one call).
// Now the same Cozmo request runs on a worker thread first, the game's own refresh is fired once it
// is back, and this hook hands the game the ready answer - copied with the model's own operator=, so
// the game gets exactly what Cozmo would have filled in. No answer yet, older than 20 s, already
// used, or a failure: the real call, as before - nothing can end up worse than today.
namespace MmPrefetch
{
	constexpr size_t kCfgSize = 0x9608;   // sizeof(cozmo::model::MatchmakingConfiguration) - the exe's array stride
	constexpr int kCfgMax = 16;           // the exe passes a 16-entry array (0xC3D858)
	typedef bool (*FnList)(void* out, int* count, void* error);
	typedef void* (*FnCtor)(void* self);
	typedef void (*FnDtor)(void* self);
	typedef void* (*FnAssign)(void* self, const void* other);
	static FnList s_OrigList = nullptr;
	static FnCtor s_Ctor = nullptr, s_ErrCtor = nullptr;
	static FnDtor s_Dtor = nullptr;
	static FnAssign s_Assign = nullptr;
	static SRWLOCK s_Lock = SRWLOCK_INIT;
	static std::atomic<int> s_State{ 0 };      // 0 not started / off, 1 running, 2 ready, 3 failed, 4 used
	static std::atomic<DWORD> s_Thread{ 0 };
	static unsigned char* s_Buf = nullptr;     // kCfgMax constructed models, owned under s_Lock
	static int s_Count = 0;
	static ULONGLONG s_DoneAt = 0;
	static std::atomic<ULONGLONG> s_FetchMs{ 0 };

	// SEH leaves: no C++ objects in these frames (C2712).
	static int CallReal(void* buf, int* count, void* err)
	{
		__try { return s_OrigList(buf, count, err) ? 1 : 0; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	}
	static bool Construct(unsigned char* buf, void* err)
	{
		__try { for (int i = 0; i < kCfgMax; ++i) s_Ctor(buf + i * kCfgSize); s_ErrCtor(err); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}
	static void Destroy(unsigned char* buf)
	{
		__try { for (int i = 0; i < kCfgMax; ++i) s_Dtor(buf + i * kCfgSize); }
		__except (EXCEPTION_EXECUTE_HANDLER) {}
	}
	static bool Copy(void* out, const unsigned char* buf, int n)
	{
		__try { for (int i = 0; i < n; ++i) s_Assign(static_cast<unsigned char*>(out) + i * kCfgSize, buf + i * kCfgSize); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}
	static void Free(unsigned char* buf) { if (buf) { Destroy(buf); VirtualFree(buf, 0, MEM_RELEASE); } }

	static DWORD WINAPI Worker(LPVOID)
	{
		s_Thread.store(GetCurrentThreadId());
		unsigned char* buf = static_cast<unsigned char*>(VirtualAlloc(nullptr, kCfgSize * kCfgMax, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
		alignas(16) static unsigned char err[0x1000];   // ErrorData (the exe gives it < 0x210 bytes)
		int count = 0, ok = 0;
		bool built = false;
		const ULONGLONG t0 = GetTickCount64();
		if (buf && (built = Construct(buf, err))) ok = CallReal(buf, &count, err);
		const ULONGLONG ms = GetTickCount64() - t0;
		s_Thread.store(0);
		s_FetchMs.store(ms);
		if (ok == 1 && count > 0 && count <= kCfgMax)
		{
			AcquireSRWLockExclusive(&s_Lock);
			s_Buf = buf; s_Count = count; s_DoneAt = GetTickCount64();
			ReleaseSRWLockExclusive(&s_Lock);
			s_State.store(2);
			RVLog::Line("MODECFG", "Mode list fetched off the game thread: " + std::to_string(count) +
				" configs in " + std::to_string(ms) + " ms");
		}
		else
		{
			if (built) Free(buf); else if (buf) VirtualFree(buf, 0, MEM_RELEASE);
			s_State.store(3);
			RVLog::Line("MODECFG", "Mode list fetch off the game thread failed (" +
				std::string(!built ? "setup" : ok < 0 ? "fault" : ok ? "bad count" : "request failed") +
				", count " + std::to_string(count) + ", " + std::to_string(ms) + " ms) - the game fetches it itself");
		}
		RVLog::Flush();
		return 0;
	}

	static bool Hook_List(void* out, int* count, void* error)
	{
		// Our own worker, or nothing ready: the real request, unchanged.
		if (GetCurrentThreadId() == s_Thread.load() || s_State.load() != 2 || !out || !count)
			return s_OrigList(out, count, error);
		unsigned char* buf = nullptr; int n = 0; ULONGLONG age = 0;
		AcquireSRWLockExclusive(&s_Lock);
		if (s_Buf) { buf = s_Buf; n = s_Count; age = GetTickCount64() - s_DoneAt; s_Buf = nullptr; }
		ReleaseSRWLockExclusive(&s_Lock);
		s_State.store(4);
		const bool served = buf && age <= 20000 && Copy(out, buf, n);
		if (served) *count = n;
		Free(buf);
		if (served)
		{
			RVLog::Line("MODECFG", "Game's mode list refresh answered from the ready fetch (" + std::to_string(n) +
				" configs, " + std::to_string(age) + " ms old) - no wait on the game thread");
			return true;
		}
		RVLog::Line("MODECFG", std::string("Ready mode list not used (") + (age > 20000 ? "too old" : "copy failed") + ") - real request");
		return s_OrigList(out, count, error);
	}

	static void Install(HMODULE cozmo)
	{
		s_ErrCtor = (FnCtor)GetProcAddress(cozmo, "??0ErrorData@@QEAA@XZ");
		void* fn = (void*)GetProcAddress(cozmo, "?ListMatchmakingConfigurations@GameClient@Cozmo@@YA_NQEAVMatchmakingConfiguration@model@cozmo@@AEAHAEAUErrorData@@@Z");
		// The hook only passes calls through until a prefetch has an answer, so it is safe on its own.
		if (fn && MH_CreateHook(fn, (void*)&Hook_List, reinterpret_cast<void**>(&s_OrigList)) == MH_OK && MH_EnableHook(fn) == MH_OK)
			Say("Cozmo::GameClient::ListMatchmakingConfigurations connected -> mode list can be fetched off the game thread");
		else
		{
			s_OrigList = nullptr;
			Say(std::string("Mode list prefetch off: ") + (fn ? "hook failed" : "ListMatchmakingConfigurations export not found"));
		}
	}

	// Start the request on a worker thread (once). False = not available (hook or a model export
	// missing): the caller just runs the game's refresh as before.
	static bool Start()
	{
		if (!s_OrigList || !s_ErrCtor) return false;
		if (!s_Ctor)
		{
			HMODULE rest = GetModuleHandleW(L"rest-api-client.dll");
			if (!rest) return false;
			s_Dtor = (FnDtor)GetProcAddress(rest, "??1MatchmakingConfiguration@model@cozmo@@UEAA@XZ");
			s_Assign = (FnAssign)GetProcAddress(rest, "??4MatchmakingConfiguration@model@cozmo@@QEAAAEAV012@AEBV012@@Z");
			FnCtor ctor = (FnCtor)GetProcAddress(rest, "??0MatchmakingConfiguration@model@cozmo@@QEAA@XZ");
			if (!s_Dtor || !s_Assign || !ctor) return false;
			s_Ctor = ctor;
		}
		int expect = 0;
		if (!s_State.compare_exchange_strong(expect, 1)) return true;
		HANDLE h = CreateThread(nullptr, 0, &Worker, nullptr, 0, nullptr);
		if (!h) { s_State.store(3); return false; }
		CloseHandle(h);
		return true;
	}
	static int State() { return s_State.load(); }
	static ULONGLONG FetchMs() { return s_FetchMs.load(); }
}

static void InstallCozmoLeafHooks(HMODULE cozmo)
{
	MmPrefetch::Install(cozmo);

	if (auto p = GetProcAddress(cozmo, "?CreateParty@Party@Cozmo@@YA_NIP6AXPEAXAEBUErrorData@@@Z0AEAU3@@Z"))
	{
		if (MH_CreateHook(p, &Hook_CozmoCreateParty, reinterpret_cast<void**>(&g_OrigCozmoCreateParty)) == MH_OK &&
			MH_EnableHook(p) == MH_OK)
			Say("Cozmo::Party::CreateParty connected -> log + pass-through");
		else
			Say("Cozmo::Party::CreateParty handler FAILED");
	}
	else Say("Cozmo::Party::CreateParty export not found");

	if (auto p = GetProcAddress(cozmo, "?IsAuthenticated@Cozmo@@YA_NXZ"))
	{
		if (MH_CreateHook(p, &Hook_IsAuthenticated, nullptr) == MH_OK &&
			MH_EnableHook(p) == MH_OK)
			Say("Cozmo::IsAuthenticated connected -> answered locally");
		else
			Say("Cozmo::IsAuthenticated handler FAILED");
	}
	else Say("Cozmo::IsAuthenticated export not found");

	if (auto p = GetProcAddress(cozmo, "?GetServerTime@Cozmo@@YANXZ"))
	{
		if (MH_CreateHook(p, &Hook_GetServerTime, nullptr) == MH_OK &&
			MH_EnableHook(p) == MH_OK)
			Say("Cozmo::GetServerTime connected -> 2022-10-15 (Season 2)");
		else
			Say("Cozmo::GetServerTime handler FAILED");
	}
	else Say("Cozmo::GetServerTime export not found");
}

// Task_CreateParty runs staged work: Cozmo -> EOS -> Platform. With no EOS
// session and no platform link, EOSWorkCompleted always reports failure, so
// the whole create task fails (engine log: "HandleCreateTaskComplete - Failed
// to create party"). The cozmo party itself exists and is all native
// matchmaking needs; the task-level bookkeeping (leader/local registration)
// never commits, which is what drives IsPartyLeader()==false -> GN-001 and
// the empty "+" party bar. Forcing the EOS and Platform stage completions to
// report success lets the task complete like retail.
typedef void(__fastcall* FnStageWorkCompleted)(void* task, void* result, char ok);
static FnStageWorkCompleted g_OrigEosWorkCompleted = nullptr;
static FnStageWorkCompleted g_OrigPlatformWorkCompleted = nullptr;
static void __fastcall Hook_EosWorkCompleted(void* task, void* result, char ok)
{
	Say("Task_CreateParty::EOSWorkCompleted -> forcing success (no EOS session)");
	g_OrigEosWorkCompleted(task, result, 1);
}
static void __fastcall Hook_PlatformWorkCompleted(void* task, void* result, char ok)
{
	Say("Task_CreateParty::PlatformWorkCompleted -> forcing success (no platform link)");
	g_OrigPlatformWorkCompleted(task, result, 1);
}

// FSheikError fill helper (exe+0x1412be7e0). Every game error funnels through
// it: {bValid,Source,System,CallCode,ErrorCode}. GN-00-1 = System General(0),
// CallCode 00, ErrorCode 1. Logging every fill + the caller's RVA pins the
// exact native raiser of any popup.
// The legal-document miss (src=0 sys=4 call=3 err=-1, raised at exe+0x1357b53).
// Counted here, reported by TickRetrievalGate, which is the code that can say
// what it is sitting on.
static std::atomic<unsigned long> g_LegalDocMisses{ 0 };

typedef char*(__fastcall* FnFillError)(char* out, uint8_t src, uint8_t sys,
                                       int call, int err, char telem);
static FnFillError g_OrigFillError = nullptr;
static char* __fastcall Hook_FillSheikError(char* out, uint8_t src, uint8_t sys,
                                          int call, int err, char telem)
{
	char rvaBuf[24];
	snprintf(rvaBuf, sizeof(rvaBuf), "%llx",
		(unsigned long long)((uint8_t*)_ReturnAddress() -
			(uint8_t*)GetModuleHandleW(nullptr)));
	Say(std::string("SheikError: src=") + std::to_string(src) +
		" sys=" + std::to_string(sys) + " call=" + std::to_string(call) +
		" err=" + std::to_string(err) + " telem=" + std::to_string(telem ? 1 : 0) +
		" caller=exe+0x" + rvaBuf);
	// sys=4 (task failure broadcast) / sys=5 (platform-auth) precede the
	// quit-match entry kick - resolve the natives' names once here so the log
	// identifies what fired before the travel hooks report.
	if (sys == 4 || sys == 5) NameKickFunctionsOnce();
	if (src == 0 && sys == 4 && call == 3 && err == -1)
		g_LegalDocMisses.fetch_add(1, std::memory_order_relaxed);
	return g_OrigFillError ? g_OrigFillError(out, src, sys, call, err, telem) : out;
}

// USheikPartyManager::IsLocalPlayerPartyLeader (exe+0x1413180b0) consults the
// SHEIK online subsystem's party interface (vtable+0xd0), whose leader flag
// our emulated EOS flow never sets -> always false. The play-button Blueprint's
// GetIsPartyLeaderOrSolo consumes it, which is why R never cycles modes and
// Play raises GN-00-1. Cozmo.dll::IsPartyLeader is the same truth the
// StartMatchmaking gate uses; defer to it.
typedef unsigned long long(__fastcall* FnIsLocalPartyLeader)(void* pm);
static FnIsLocalPartyLeader g_OrigIsLocalPartyLeader = nullptr;
static std::atomic<unsigned long> s_LeaderCalls{ 0 };
static std::atomic<int> s_LeaderLast{ -1 };
static unsigned long long __fastcall Hook_IsLocalPartyLeader(void* pm)
{
	typedef bool(__cdecl* FnCozIsLeader)(void);
	static FnCozIsLeader s_IsLeader = nullptr;
	static FnCozIsLeader s_IsInParty = nullptr;
	if (!s_IsLeader)
	{
		if (HMODULE cozmo = GetModuleHandleW(L"Cozmo.dll"))
		{
			s_IsLeader = (FnCozIsLeader)GetProcAddress(
				cozmo, "?IsPartyLeader@Party@Cozmo@@YA_NXZ");
			s_IsInParty = (FnCozIsLeader)GetProcAddress(
				cozmo, "?IsInParty@Party@Cozmo@@YA_NXZ");
		}
	}
	// Not in any party = playing solo = "leader or solo" (owner 2026-12-16). The game asks for its 1-member party
	// before sign-in has finished; that first request never completes, the retry lands ~20 s later, and the main
	// menu - drawn in between with "not the leader" - kept saying "Waiting On Party Leader" until a party event
	// (an invite) redrew it. Someone IN a party still gets the real answer.
	const unsigned long long r = s_IsLeader
		? ((s_IsLeader() || (s_IsInParty && !s_IsInParty())) ? 1ull : 0ull)
		: (g_OrigIsLocalPartyLeader ? g_OrigIsLocalPartyLeader(pm) : 0ull);
	s_LeaderCalls.fetch_add(1, std::memory_order_relaxed);
	s_LeaderLast.store(static_cast<int>(r), std::memory_order_relaxed);
	return r;
}

// exe+0x13CAA60 is a one-instruction thunk (mov rcx,rdx ; jmp) into the
// session token getter. The travel-URL builder calls it as
//   getter(session, &outFString)
// where outFString is an FString { wchar_t* Data; int32 Num; int32 Max }.
// Returning an empty string makes the builder take its native no-token path:
// it skips appending "?EncryptionToken=<id>" AND "?UseEAC=true" entirely
// (that whole branch only runs when a token exists), producing the same
// tokenless browse the DS already accepts ('Welcomed by server', map loads)
// without skipping any of the builder's other work.
// The thunk wraps the local-id getter, which returns a bool, and other callers
// test it: DownloadPlayerData / UploadPlayerData check only AL and log "failed
// to retrieve CozmoId" when it is 0. Returning the out pointer here made that
// depend on the stack address - about 1 launch in 16 its low byte was 0 and
// player data never downloaded (stuck lobby). The travel builder ignores the
// return value, so always report success.
static uint64_t __fastcall Hook_GetEncryptionToken(void* /*session*/, void* outFString)
{
	uint8_t* f = reinterpret_cast<uint8_t*>(outFString);
	*reinterpret_cast<void**>(f) = nullptr;                    // Data
	*reinterpret_cast<int32_t*>(f + 8) = 0;                    // Num
	*reinterpret_cast<int32_t*>(f + 12) = 0;                   // Max
	return 1;
}

bool SetEngineFString(void* fstr, const wchar_t* text, int32_t len);
static void QuietOurTicksFor(unsigned long long ms);   // defined with the tick body
static bool TicksAreQuiet();                           // ditto - a world travel is in flight
// When the Create Restricted Match screen was shown: the custom-match rows are attached under its
// Match Mode row shortly after (0 = nothing pending). One object-array scan per showing, no more.
static ULONGLONG g_CreateRowsAttachAt = 0;
static UWBP_Sheik_MultiToggle_C* LiveMatchModeRow();   // the live Create screen Match Mode row
static std::string NarrowFStr(const FString& s); // defined below
static void DumpFunctionScript(UFunction* fn); // defined below
static void DumpScriptBinary(UFunction* fn);  // defined below (dev script dump)

// exe+0x30B90D0: the sink FUN_1430b90d0 that appends the travel-URL options
// blob (built by FUN_1414261c0) to the Browse URL, then frees the FString's
// Data via the engine allocator. Native matchmaking travel never appends
// ?PartyId=/?PartySize=/?PartyLeader=, so the DS (Beta Version/dllmain.cpp,
// AssignPartyTeams) sees unrelated solo connections and never forms a team
// (see PARTY_TEAMS_HANDOFF.md issue #2). Rewrite the opts FString here
// — after the builder has already decided the token path, before the URL is
// committed — appending our own party fields when this is a real matchmaking
// travel (detected by the "EncryptionToken" marker the builder always emits)
// and we're in a Cozmo party. Solo players still carry a party id (every
// logged-in player owns a 1-member Cozmo "team party") but the DS skips any
// party with <2 connected members, so tagging solo travel is harmless.
typedef void(__fastcall* FnTravelSink)(void*, void*, char, void*);
static FnTravelSink g_OrigTravelSink = nullptr;

// USheikMatchmakingCallbacks::StartMatchmaking — hook to intercept restricted matches
// and route through our working custom-match path (RVQueueCustomMatch + TickCustomMatchRequest).
// Native StartMatchmaking crashes during travel for restricted matches; our path works.
// StartMatchmaking is a UFunction, so the reroute happens in PatchProcessEvent (search for
// "the game's own StartMatchmaking for a RESTRICTED match") - no native hook and no RVA. The
// native-hook typedef that used to sit here was never installed.

// Cozmo::Party::GetPartyMembers(PartyMember* buf, uint64 cap, uint64& outCount,
// bool includeSelf) — the PartyMember record layout is unresolved, so this
// only ever trusts outCount (cap=0 means the function must not touch buf,
// regardless of sizeof(PartyMember)). Used solely to correct PartySize: the
// only other source, GetPartyMemberNames(), returns a self-duplicated list
// (see handoff's "PartySize caveat").
static uint64_t CozmoPartyMemberCount()
{
	HMODULE cozmo = GetModuleHandleW(L"Cozmo.dll");
	if (!cozmo) return 0;
	typedef void(__cdecl* FnGetMembers)(void*, uint64_t, uint64_t&, bool);
	static FnGetMembers fn = nullptr;
	static bool resolved = false;
	if (!resolved)
	{
		resolved = true;
		fn = reinterpret_cast<FnGetMembers>(GetProcAddress(cozmo,
			"?GetPartyMembers@Party@Cozmo@@YAXPEAUPartyMember@12@_KAEA_K_N@Z"));
	}
	if (!fn) return 0;
	__try
	{
		auto isInParty = reinterpret_cast<bool(__cdecl*)()>(GetProcAddress(cozmo, "?IsInParty@Party@Cozmo@@YA_NXZ"));
		if (!isInParty || !isInParty()) return 0;
		uint64_t count = 0;
		uint8_t dummy = 0;
		fn(&dummy, 0, count, false);
		return count < 4 ? count + 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// The game's own "Fill Teammates" setting (USheikSavedSettings::bTeamFillSettings,
// 0x11F). Sent as ?Fill= so the DS can pack fill players into Duos/Trios/Squads
// teams - Fill off plays as its own team. 0 when it can't be read. SEH leaf.
static int ReadTeamFillSettingLeaf()
{
	__try
	{
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!w || !w->OwningGameInstance) return 0;
		auto* gi = reinterpret_cast<USheikGameInstance*>(w->OwningGameInstance);
		if (!gi->IsA(USheikGameInstance::StaticClass()) || !gi->SheikSavedSettings) return 0;
		return gi->SheikSavedSettings->bTeamFillSettings ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// SEH leaf: builds "<original opts>?PartyId=<id>?PartySize=<n>?PartyLeader=<0|1>?Fill=<0|1>"
// into outBuf when this is matchmaking travel and we're in a Cozmo party.
// The party the BACKEND matched us with (launcher -> PARTYMATCH|id|size|leader, sent when matchmaking places
// the party). Joins use it instead of this game's own Cozmo party state, which can be stale at travel time
// (an invite that didn't land, the rebind watchdog) - then friends landed on different teams. Written on the
// bridge thread, read at travel: SRWLOCK.
static SRWLOCK g_BackendPartyLock = SRWLOCK_INIT;
static wchar_t g_BackendPartyId[96] = {};
static int g_BackendPartySize = 0;
static bool g_BackendPartyLeader = false;
static ULONGLONG g_BackendPartyAt = 0;
static const ULONGLONG kBackendPartyFreshMs = 3 * 60 * 1000;   // match found -> travel takes seconds
void RVSetBackendParty(const std::string& id, int size, bool leader)
{
	AcquireSRWLockExclusive(&g_BackendPartyLock);
	size_t n = 0;
	for (; n < id.size() && n < 95; ++n) g_BackendPartyId[n] = static_cast<wchar_t>(static_cast<unsigned char>(id[n]));
	g_BackendPartyId[n] = L'\0';
	g_BackendPartySize = size;
	g_BackendPartyLeader = leader;
	g_BackendPartyAt = GetTickCount64();
	ReleaseSRWLockExclusive(&g_BackendPartyLock);
	Say("PARTYMATCH from the launcher: PartyId=" + id + " size=" + std::to_string(size) + " leader=" + (leader ? "1" : "0"));
}
// ---- Custom (restricted) matches ------------------------------------------------------------
// The launcher collects the mode, the invite code and the join timer, then sends
//   CUSTOMMATCH|<create|join>|<config>|<CODE>|<joinTimerSeconds>|<openToPublic 0/1>
// over the bridge. StartMatchmaking has to run on the game thread, so the request is parked here
// and picked up by the job tick. Nothing is patched: it ends in a native UFunction call.
static SRWLOCK g_CustomLock = SRWLOCK_INIT;
static std::string g_CustomConfig, g_CustomCode;
static int  g_CustomJoinTimer = 0;
static bool g_CustomOpenToPublic = false;
static bool g_CustomCreate = false;
static volatile LONG g_CustomPending = 0;
void RVSetPreferredCustomConfig(const std::string& cfg);   // defined below

void RVQueueCustomMatch(const std::string& config, const std::string& code,
                        int joinTimer, bool openToPublic, bool create)
{
	// The in-game Match Mode list can come up empty; remember what the host picked here so a
	// native create/join falls back to the same mode instead of always Solos.
	RVSetPreferredCustomConfig(config);
	AcquireSRWLockExclusive(&g_CustomLock);
	g_CustomConfig = config;
	g_CustomCode = code;
	g_CustomJoinTimer = joinTimer;
	g_CustomOpenToPublic = openToPublic;
	g_CustomCreate = create;
	ReleaseSRWLockExclusive(&g_CustomLock);
	InterlockedExchange(&g_CustomPending, 1);
	Say(std::string("CUSTOMMATCH queued: ") + (create ? "create" : "join") +
		" config='" + config + "' code='" + code + "' joinTimer=" + std::to_string(joinTimer) +
		" openToPublic=" + (openToPublic ? "1" : "0"));
}
// The Restricted Matches buttons in Settings > Social are gated on the
// "RestrictedMatchCreation" feature/wallet entitlement. The account does own it
// (the backend grants the whole catalog), but the client-side wallet/feature
// tables may still be empty when Settings is opened. The game ships a debug
// helper for exactly this: USheikGameInstance::TestUnlockRestrictedMatchCreationEntitlement.
// The launcher (or a test harness) asks for it over the bridge; it runs on the
// game thread from the job tick, like every other UObject touch.
static volatile LONG g_UnlockRestrictedPending = 0;
void RVRequestRestrictedUnlock()
{
	InterlockedExchange(&g_UnlockRestrictedPending, 1);
	Say("RESTRICTED unlock requested (TestUnlockRestrictedMatchCreationEntitlement)");
}

// Read every input the Settings > Social Restricted Matches buttons decide on, in one go,
// so a single click says which one is wrong instead of us inferring it from a popup. The
// widget's own Blueprint (dumped 2026-10-22) uses exactly these:
//   button enabled   = IsWalletAssetUnlocked(GetRestrictedMatchWalletId())
//                      AND NOT ShouldDisableRestrictedMatchCreateandJoinButtons()
//   ShouldDisable... = IsInMatchmaking OR GetIsDemoBuild OR NOT IsInFrontend
//   click accepted   = IsCrossplayEnabled = SavedSettings.bEnableCrossplay AND HasUserPrivilege
// Nothing is written - every value is a ProcessEvent call on the game's own functions.
static volatile LONG g_GateProbePending = 0;
void RVRequestGateProbe()
{
	InterlockedExchange(&g_GateProbePending, 1);
	Say("GATEPROBE requested");
}

// Game thread: take the parked request, if there is one.
static bool TakePendingCustomMatch(std::string& config, std::string& code,
                                   int& joinTimer, bool& openToPublic, bool& create)
{
	if (!InterlockedCompareExchange(&g_CustomPending, 0, 1)) return false;
	AcquireSRWLockShared(&g_CustomLock);
	config = g_CustomConfig; code = g_CustomCode;
	joinTimer = g_CustomJoinTimer; openToPublic = g_CustomOpenToPublic; create = g_CustomCreate;
	ReleaseSRWLockShared(&g_CustomLock);
	return true;
}

// The backend's party for this match, if it arrived in the last few minutes.
static bool ReadBackendParty(wchar_t* id, size_t cap, int* size, bool* leader)
{
	AcquireSRWLockShared(&g_BackendPartyLock);
	const bool fresh = g_BackendPartyAt && g_BackendPartyId[0] && GetTickCount64() - g_BackendPartyAt < kBackendPartyFreshMs;
	if (fresh) { wcsncpy_s(id, cap, g_BackendPartyId, _TRUNCATE); *size = g_BackendPartySize; *leader = g_BackendPartyLeader; }
	ReleaseSRWLockShared(&g_BackendPartyLock);
	return fresh;
}
static bool BackendPartyFresh()
{
	wchar_t id[96]; int sz = 0; bool ld = false;
	return ReadBackendParty(id, 96, &sz, &ld);
}

// why: set whenever no party fields are appended (logged by the caller - this function can't log inside
// __try). usedBackend: the fields came from the backend's party. localPid: this game's own Cozmo party id.
static bool BuildPartyTravelOptionsLeaf(const void* origOpts, wchar_t* outBuf,
	size_t outCap, int32_t* outLen, const char** why, bool* usedBackend, wchar_t* localPid, size_t localCap)
{
	*why = ""; *usedBackend = false; if (localCap) localPid[0] = L'\0';
	wchar_t backendId[96] = {};
	int backendSize = 0;
	bool backendLeader = false;
	const bool haveBackend = ReadBackendParty(backendId, 96, &backendSize, &backendLeader);

	// Custom match context (if any) — prepare outside __try
	bool isCustomMatch = false;
	wchar_t customCodeW[96] = {};
	if (!g_CustomCode.empty())
	{
		customCodeW[0] = L'\0';
		for (size_t i = 0; i < g_CustomCode.size() && i < 95; ++i)
			customCodeW[i] = static_cast<wchar_t>(g_CustomCode[i]);
		customCodeW[(g_CustomCode.size() < 95 ? g_CustomCode.size() : 95)] = L'\0';
		isCustomMatch = true;
	}

	__try
	{
		struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
		auto* src = reinterpret_cast<const FSL*>(origOpts);
		if (!src->Data || src->Count <= 1) { *why = "empty travel options"; return false; }
		if (!wcsstr(src->Data, L"EncryptionToken")) { *why = "not matchmaking travel (no EncryptionToken) - none appended"; return false; }

		HMODULE cozmo = GetModuleHandleW(L"Cozmo.dll");
		typedef bool(__cdecl* CozBoolFn)();
		typedef const wchar_t*(__cdecl* CozStrFn)();
		auto isIn = cozmo ? reinterpret_cast<CozBoolFn>(GetProcAddress(cozmo, "?IsInParty@Party@Cozmo@@YA_NXZ")) : nullptr;
		auto isLeader = cozmo ? reinterpret_cast<CozBoolFn>(GetProcAddress(cozmo, "?IsPartyLeader@Party@Cozmo@@YA_NXZ")) : nullptr;
		auto partyId = cozmo ? reinterpret_cast<CozStrFn>(GetProcAddress(cozmo, "?GetPartyID@Party@Cozmo@@YAPEB_WXZ")) : nullptr;
		const wchar_t* local = isIn && isIn() && partyId ? partyId() : nullptr;
		if (local && *local && localCap) wcsncpy_s(localPid, localCap, local, _TRUNCATE);
		if (!haveBackend && !cozmo) { *why = "Cozmo.dll not loaded - none appended"; return false; }
		if (!haveBackend && (!local || !*local) && !isCustomMatch) { *why = "not in a Cozmo party and no custom match - none appended"; return false; }

		// The backend's party wins; this game's own party state is only the fallback.
		const wchar_t* pid = haveBackend ? backendId : local;
		const bool leader = haveBackend ? backendLeader : (isLeader && isLeader());
		const uint64_t count = haveBackend ? static_cast<uint64_t>(backendSize) : CozmoPartyMemberCount();
		*usedBackend = haveBackend;

		// For custom matches, ensure a party ID exists (use custom code as party ID if none)
		const wchar_t* usePid = pid;
		if (isCustomMatch && (!usePid || !*usePid)) usePid = customCodeW;

		// ?Name= is the stock UE4 login option - AGameModeBase::InitNewPlayer
		// parses it and calls ChangeName, so the DS sets replicated
		// PlayerState->PlayerName to our guest name instead of the
		// machine-name fallback (DESKTOP-XXXX) the teammate HUD would
		// otherwise bind to.
		const int n = _snwprintf_s(outBuf, outCap, _TRUNCATE,
			L"%ls?PartyId=%ls?PartySize=%llu?PartyLeader=%d?Fill=%d?Name=%ls?RestrictedSessionGameCode=%ls",
			src->Data, usePid ? usePid : L"", (unsigned long long)(count ? count : 1ull),
			leader ? 1 : 0, ReadTeamFillSettingLeaf(), UrlSafeGuestName().c_str(),
			isCustomMatch ? customCodeW : L"");
		if (n <= 0) { *why = "travel options too long for the 512-character buffer - none appended"; return false; }
		*outLen = static_cast<int32_t>(wcslen(outBuf)) + 1;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

namespace PgQueue { static void NoteJoinCalled(); }   // the Playground queue, defined further down

static bool TravelOptionsAreMatchmaking(void* opts)
{
	__try
	{
		struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
		const auto* src = reinterpret_cast<const FSL*>(opts);
		return src && src->Data && src->Count > 1 && wcsstr(src->Data, L"EncryptionToken") != nullptr;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void ClearTeammateHudLinks(const char* why, bool all);   // GC crash guard, defined below
static void __fastcall Hook_TravelOptionsSink(void* a, void* b, char c, void* opts)
{
	// EVERY travel passes through here, just before the engine Browses to the server.
	// That makes it the one reliable place to stand our per-tick work down: a moment later
	// the old world is torn down and FAsyncPurge walks the objects we would be reading.
	//
	// Restricted travel reached this point without ever going through the paths that
	// already call QuietOurTicksFor, so our ticks kept running into the teardown. Doing it
	// here covers regular and custom matches alike, and needs no new hook. (2026-10-26)
	QuietOurTicksFor(15000);   // this also closes the Match Mode scan window
	CustomMatch::OnTravelStarting();
	// A matchmaking travel is being built: Browse/LoadMap happen a few milliseconds from now and
	// the frontend is torn down under it. From here on nothing of ours may run - not the per-frame
	// jobs (their 2 s scans walk the object array FAsyncPurge is deleting) and not the per-event
	// processing either (the restricted Create screen re-armed its Match Mode scan window on every
	// event on that widget, so a confirm could leave it armed straight through the teardown).
	// This is the documented FAsyncPurge crash: "Runnable thread FAsyncPurge crashed" ~0.4 s
	// after LoadMap. It has to happen here because the game's own StartMatchmaking never passes
	// through ProcessEvent, so there is no earlier hook on this path.
	if (TravelOptionsAreMatchmaking(opts))
	{
		PgQueue::NoteJoinCalled();
		// The teammate HUD still points at the MENU world's controller + player state (the party HUD
		// drives it there). That world is freed by the load, and the garbage collector right after it
		// followed the link into freed memory: exe+0x172D671, full dump 2026-10-30 (tester, 1 s after
		// loading into a Solos match - CurrentPlayerState +0x438 held a reused D3D buffer). The
		// travel-time clear never ran on this path - matchmaking travel is native, no ClientTravel
		// passes through ProcessEvent - so it runs here, before our jobs stand down.
		ClearTeammateHudLinks("matchmaking travel", true);
		QuietOurTicksFor(20000);
		Say("TRAVEL matchmaking travel is being built - our jobs stand down for 20s");
		RVLog::Flush();   // the crash loses the buffered tail; keep this line on disk
	}

	wchar_t buf[512];
	int32_t len = 0;
	const char* why = "";
	bool usedBackend = false;
	wchar_t localPid[96] = {};
	if (BuildPartyTravelOptionsLeaf(opts, buf, 512, &len, &why, &usedBackend, localPid, 96) && SetEngineFString(opts, buf, len))
	{
		std::string narrow;
		for (wchar_t* p = buf; *p; ++p) narrow += (*p < 128) ? (char)*p : '?';
		Say("Travel options rewritten with party fields: '" + narrow + "'");
		if (usedBackend)
		{
			std::string local;
			for (wchar_t* p = localPid; *p; ++p) local += (*p < 128) ? (char)*p : '?';
			Say("Travel party fields: using the backend's party; local PartyId='" + local + "' ignored");
		}
	}
	else if (why && *why)
		Say(std::string("Travel party fields: ") + why);
	if (g_OrigTravelSink) g_OrigTravelSink(a, b, c, opts);
}

// exe+0x128D720: a pawn's team/teammate UI update. It walks the local player's
// teammate list looking for this pawn's PlayerState (pawn+0x240) and, on a match,
// reads Cast<PlayerState>(pawn)->+0x3A0. Right after the DS builds a party team,
// a teammate's pawn can arrive before its PlayerState (pawn+0x240 == null) while
// the replicated teammate list still holds an unresolved (null) slot - null
// "matches" null, the cast returns null and the game crashes (live 2026-09-27:
// both Duos party leaders crashed together ~300 ms after the team build, AV
// reading 0x3A0 at exe+0x128D91E). Run it guarded: a fault skips the rest of this
// one update; the next update (once the PlayerState has replicated) runs normally.
typedef uintptr_t(__fastcall* FnTeamPawnUpdate)(void*, void*, void*, void*);
static FnTeamPawnUpdate g_OrigTeamPawnUpdate = nullptr;
static volatile LONG g_TeamPawnFaults = 0;

static bool CallTeamPawnUpdateGuarded(void* a, void* b, void* c, void* d, uintptr_t* ret)
{
	__try { *ret = g_OrigTeamPawnUpdate(a, b, c, d); return true; }
	__except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
	{ return false; }
}

static uintptr_t __fastcall Hook_TeamPawnUpdate(void* pawn, void* b, void* c, void* d)
{
	uintptr_t ret = 0;
	if (!CallTeamPawnUpdateGuarded(pawn, b, c, d, &ret))
	{
		const LONG n = InterlockedIncrement(&g_TeamPawnFaults);
		if (n <= 10)
			Say("Team pawn update faulted (teammate PlayerState not replicated yet) - skipped, count=" + std::to_string(n));
	}
	return ret;
}

// Test clients only (-RVTestKeeper): a FULL memory dump when the client hits the
// garbage-collector crash at exe+0x172D671 - the GC following an object reference to
// freed/reused memory, 1-2 s after loading into a BR match (5 hits 2026-09-27/28). The
// engine's own minidump has no heap, so it cannot say WHICH object holds the bad
// reference; a full dump can. First-chance vectored handler, matched on that exact
// instruction, written once per process, then the crash proceeds as before.
static uintptr_t g_GcCrashSite = 0;
static volatile LONG g_GcFullDumpWritten = 0;

static LONG CALLBACK GcCrashFullDumpVeh(EXCEPTION_POINTERS* ep)
{
	if (!ep || !ep->ExceptionRecord || !g_GcCrashSite) return EXCEPTION_CONTINUE_SEARCH;
	// Anywhere in the GC reference-walk function (start exe+0x172D220): it has faulted at
	// +0x449 and +0x451 - a garbage object index hits either the chunk load or the item read.
	const uintptr_t at = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
	if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
		at < g_GcCrashSite - 0x451 || at >= g_GcCrashSite - 0x451 + 0x700)
		return EXCEPTION_CONTINUE_SEARCH;
	if (InterlockedExchange(&g_GcFullDumpWritten, 1) != 0) return EXCEPTION_CONTINUE_SEARCH;

	wchar_t dir[MAX_PATH] = {};
	if (!GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH)) return EXCEPTION_CONTINUE_SEARCH;
	wchar_t path[MAX_PATH + 96];
	_snwprintf_s(path, _countof(path), _TRUNCATE, L"%s\\Rumbleverse\\Saved\\Crashes\\RVFullDump-GC-%lu-%llu.dmp",
		dir, GetCurrentProcessId(), (unsigned long long)GetTickCount64());
	HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;
	MINIDUMP_EXCEPTION_INFORMATION mei{ GetCurrentThreadId(), ep, FALSE };
	MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), h,
		static_cast<MINIDUMP_TYPE>(MiniDumpWithFullMemory | MiniDumpWithHandleData | MiniDumpWithThreadInfo |
			MiniDumpWithUnloadedModules), &mei, nullptr, nullptr);
	CloseHandle(h);
	return EXCEPTION_CONTINUE_SEARCH;   // let the game's own crash handling run as before
}

// exe+0x129CF40: "logged into EOS" check on the SHEIK OSS — resolves the
// subsystem's identity interface and requires login status == 2 (LoggedIn).
// The EOS backend is dead so that never happens; in our world Cozmo auth IS
// the login. Two consumers: USheikPartyManager::ConsumePendingInvites (drops
// queued party invites with "Not logged into Cozmo and EOS") and the
// BP-visible IsUserLoggedIntoEOS thunk (exe+0x14D03A0). Forcing true lets
// pending invites surface natively.
static char __fastcall Hook_IsLoggedIntoEOS(void* mgr)
{
	return 1;
}

// exe+0x129CE70: the SHEIK-side login check right next to the EOS one —
// ConsumePendingInvites requires BOTH to pass. Guest auth establishes the
// Cozmo session but never flips the SHEIK OSS login-status field it reads,
// so this reports 0 and pending invites were silently dropped.
static char __fastcall Hook_IsLoggedIntoSheik(void* mgr)
{
	return 1;
}

// exe+0xBE3FC0: FSheikSubsystem::GetPlatformAuthCode(delegate) — reads the
// EOS identity's GetAuthToken FString; an empty token (<2 chars) makes it
// invoke the bound delegate with success=0, which fails
// FSheikTask_SyncOfflinePurchases at OnGetPlatformAuthCodeComplete before it
// ever reaches UpdatePlatformEntitlements. There is no EOS login in native
// mode, so the OSS account map is always empty and the task can never pass.
// The delegate invoke is impl->vtable[10](impl, success, &tokenStr, &errStr);
// we answer it ourselves with success=1 and a static dummy token. The task
// then runs UpdatePlatformEntitlements (backend accepts any token), completes
// natively, and its completion handler (exe+0x142FE60) populates the wallet
// map and sets the ready flag at wallet+0x88 — unlocking title-card customize,
// store ownership and every entitlement-gated panel.
typedef void(__fastcall* FnSheikAuthCode)(void* self, void** delegate);
static FnSheikAuthCode g_OrigSheikAuthCode = nullptr;
// SEH leaf: invokes the bound delegate with success=1 + dummy token.
// Returns 1 when the delegate was invoked.
static int SheikAuthCodeFakeLeaf(void** delegate)
{
	__try
	{
		if (!delegate || !*delegate ||
			*reinterpret_cast<int*>(delegate + 1) == 0)
			return 0;
		// FString { Data, Num, Max } — the callee copies it, so a local
		// buffer is safe for the synchronous invoke.
		wchar_t tokBuf[] = L"eyJhbGciOiJSUzI1NiJ9.eyJzdWIiOiJkZXYifQ.dummy";
		struct FStr { void* data; int32_t num; int32_t max; };
		FStr token{ tokBuf, (int32_t)(sizeof(tokBuf) / sizeof(wchar_t)),
		            (int32_t)(sizeof(tokBuf) / sizeof(wchar_t)) };
		FStr err{ nullptr, 0, 0 };
		void* impl = *delegate;
		auto invoke = (*reinterpret_cast<void(__fastcall***)(void*,
			unsigned long long, void*, void*)>(impl))[10];
		if (!invoke) return 0;
		invoke(impl, 1ull, &token, &err);
		return 1;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static void __fastcall Hook_SheikAuthCode(void* self, void** delegate)
{
	if (SheikAuthCodeFakeLeaf(delegate) == 1)
	{
		static int s_Logged = 0;
		if (++s_Logged <= 5)
			Say("GetPlatformAuthCode: faked EOS token -> success (exe+0xBE3FC0)");
		return;
	}
	if (g_OrigSheikAuthCode) g_OrigSheikAuthCode(self, delegate);
}

static USheikMainMenu* FindVisibleMainMenu(); // defined below

// One-time name resolution for the natives involved in the quit-match kick:
// scans every UFunction's Func pointer (native UFunctions point straight at
// their implementation/thunk) so the log records real names for the RVAs we
// decompiled in Ghidra. Runs on the first SheikError - ~250ms before the kick
// fires - so the names land in the log ahead of the travel.
static void NameKickFunctionsOnce()
{
	static bool s_Done = false;
	if (s_Done) return;
	s_Done = true;
	const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
	static const uint32_t kRvas[] = {
		0x1319470,  // FUN_141319470: party-leave + unconditional SheikEntry browse
		0x12c9d10,  // FUN_1412c9d10: conditional SheikEntry browse
		0x14caef5,  // thunk -> 141319470 (likely a UFunction::Func target)
		0x13b8a30,  // sys=4 error broadcast helper
		0x142d770,  // FSheikTask_SyncOfflinePurchases::OnGetPlatformAuthCodeComplete
		0x129f840,  // party/session leave inside the kick
		0x30b90d0,  // browse/opts sink
	};
	for (UFunction* f : UObject::FindObjects<UFunction>())
	{
		if (!f || !f->Func) continue;
		const uintptr_t fn = reinterpret_cast<uintptr_t>(f->Func);
		if (fn < base || fn - base > 0x6000000) continue;
		const uint32_t rva = static_cast<uint32_t>(fn - base);
		for (uint32_t want : kRvas)
			if (rva == want)
				Say("NATIVE-NAME exe+0x" + std::to_string(want) +
				    " = " + f->GetFullName());
	}
}

// exe+0x141319470 (FUN_141319470): the native "leave party + browse to
// SheikEntry" frontend kick - reached through a vtable/delegate thunk
// (exe+0x14caef5), not a direct call. On Quit Match the frontend map is
// already resident when a native error listener fires this (that is the
// OnPartyLeft -> SheikEntry_C::ReceiveBeginPlay -> TS-11-1 sequence in the
// log even with the BP sync-error handlers suppressed). Swallowing it while
// the frontend is up keeps the player in the lobby with the party intact;
// outside the frontend it still runs so genuine logout/error flows work.
typedef void(__fastcall* FnEntryTravel)(void*, void*, void*, void*);
static FnEntryTravel g_OrigEntryTravel = nullptr;
static FnEntryTravel g_OrigEntryTravelCond = nullptr;

static bool KickGuardInFrontend()
{
	__try
	{
		return FindVisibleMainMenu() != nullptr;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The swallowed function did the party teardown AND the SheikEntry travel in
// one shot. Keeping the travel swallowed is right, but on a real leave/kick
// the membership is already gone at cozmo level while pm keeps its bound
// party + leader flag - the lobby then reads "party leader" of a party that
// no longer exists until the watchdog clears it (~8-13s). Run just the pm
// leave here so the lobby resets immediately. Quit-match error kicks still
// hold membership (IsInParty stays true), so the party survives those.
static void SwallowedKickPartyTeardown(const char* tag)
{
	if (!CozmoNotInPartyLeaf()) return; // still a member -> quit-match path, keep party
	USheikPartyManager* pm = FindLiveObject<USheikPartyManager>();
	if (!pm) return;
	const int r = NativeLeavePartyLeaf(pm);
	Say(std::string(tag) + ": membership already gone - pm LeaveParty teardown ret=" +
		std::to_string(r));
}

static void __fastcall Hook_EntryTravelUncond(void* a, void* b, void* c, void* d)
{
	if (KickGuardInFrontend())
	{
		char rva[24];
		snprintf(rva, sizeof(rva), "%llx",
			(unsigned long long)((uint8_t*)_ReturnAddress() -
				(uint8_t*)GetModuleHandleW(nullptr)));
		Say(std::string("FrontendToEntry kick swallowed (frontend already up) caller=exe+0x") + rva);
		SwallowedKickPartyTeardown("FrontendToEntry");
		return;
	}
	if (g_OrigEntryTravel) g_OrigEntryTravel(a, b, c, d);
}

static void __fastcall Hook_EntryTravelCond(void* a, void* b, void* c, void* d)
{
	if (KickGuardInFrontend())
	{
		char rva[24];
		snprintf(rva, sizeof(rva), "%llx",
			(unsigned long long)((uint8_t*)_ReturnAddress() -
				(uint8_t*)GetModuleHandleW(nullptr)));
		Say(std::string("FrontendToEntry cond-kick swallowed (frontend already up) caller=exe+0x") + rva);
		SwallowedKickPartyTeardown("FrontendToEntry cond");
		return;
	}
	if (g_OrigEntryTravelCond) g_OrigEntryTravelCond(a, b, c, d);
}

bool SetEngineFString(void* fstr, const wchar_t* text, int32_t len);

// exe+0x12F9620: USheikPartyManager::HandleQueryPartyMemberAccountInfoComplete.
// ConsumePendingInvites case 3 resolves the inviter's account, then this
// callback iterates result records (stride 0x2F0 = sizeof(FSheikPlayerAccount))
// and only proceeds to QueryExternalCommunicationPermissionsOnInvite when the
// record's nested Cozmo.CozmoId FString (record+0x30, Num at +0x38) is
// non-empty. If the GetAccounts task leaves the nested Cozmo struct blank the
// invite is swallowed silently right after "CALLBACK HIT". Backfill CozmoId
// (and the top-level CozmoId at +0x10) from the pending-invite inviter id
// (pm+0x978) so the native chain continues; log what arrived either way.
struct QpaiDiag { int Count; int Fixed; wchar_t InviterId[96]; wchar_t PartyId[96]; wchar_t InviteTs[96]; wchar_t FirstId[96]; char Reason; char Success; };
static QpaiDiag s_QpaiDiag;

// Pending incoming invites captured at HandleQPMAIC time (pm+0x978/0x988/0x998
// are the live FPartyInvitation triple). InjectBackendFriends re-stamps these
// onto roster entries so a roster refresh can't erase the "Invited" overlay.
// std::list: node addresses (and their wstring buffers) must stay stable —
// pushed FStrings borrow the buffers.
struct PendingInvite { std::wstring From, Party, Ts; ULONGLONG AtMs; };
static std::list<PendingInvite> s_PendingInvites;
// Deferred slot-prompt drive, armed when a genuine received invite (reason=1)
// completes its account query. Fired on the party tick so widget calls run on
// the game thread with the menu tree resolved.
static ULONGLONG s_InvitePromptAt = 0;
// Bumped on every record/expiry so InjectBackendFriends re-pushes - the
// roster generation alone doesn't change when an invite arrives, which
// left stamped entries sitting in `entries` never reaching the widget.
static uint64_t s_PendingInvitesGen = 0;
// Erased/retired invite strings — kept alive so a widget still referencing a
// stamped FString never reads freed memory.
static std::deque<std::wstring> s_RetiredStrings;

static void QpaiInspectLeaf(void* ctx, void* results, char success)
{
	__try
	{
		struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
		void* pm = ctx ? *reinterpret_cast<void**>(ctx) : nullptr;
		char reason = ctx ? *reinterpret_cast<char*>(reinterpret_cast<uint8_t*>(ctx) + 8) : (char)0;
		s_QpaiDiag.Success = success;
		s_QpaiDiag.Reason = reason;
		s_QpaiDiag.Count = 0;
		s_QpaiDiag.Fixed = 0;
		s_QpaiDiag.InviterId[0] = 0;
		s_QpaiDiag.PartyId[0] = 0;
		s_QpaiDiag.InviteTs[0] = 0;
		s_QpaiDiag.FirstId[0] = 0;
		const int kF[3] = { 0x978, 0x988, 0x998 };
		wchar_t* dsts[3] = { s_QpaiDiag.InviterId, s_QpaiDiag.PartyId, s_QpaiDiag.InviteTs };
		for (int i = 0; i < 3; ++i)
		{
			auto* fs = pm ? reinterpret_cast<FSL*>(reinterpret_cast<uint8_t*>(pm) + kF[i]) : nullptr;
			if (fs && fs->Data && fs->Count > 1)
			{
				int c = fs->Count - 1; if (c > 95) c = 95;
				memcpy(dsts[i], fs->Data, c * sizeof(wchar_t));
				dsts[i][c] = 0;
			}
		}
		auto* inv = pm ? reinterpret_cast<FSL*>(reinterpret_cast<uint8_t*>(pm) + 0x978) : nullptr;
		auto* arr = reinterpret_cast<FSL*>(results);
		if (!arr) return;
		s_QpaiDiag.Count = arr->Count;
		if (!arr->Data || arr->Count <= 0) return;
		for (int i = 0; i < arr->Count; ++i)
		{
			// Byte offsets into the game's own records (0x2f0 bytes each): plain address arithmetic, never typed-pointer scaling.
			const uintptr_t rec = reinterpret_cast<uintptr_t>(arr->Data) + static_cast<uintptr_t>(i) * 0x2f0u;
			auto* cz = reinterpret_cast<FSL*>(rec + 0x30u);
			if (i == 0 && cz->Data && cz->Count > 1)
			{
				int c = cz->Count - 1; if (c > 95) c = 95;
				memcpy(s_QpaiDiag.FirstId, cz->Data, c * sizeof(wchar_t));
				s_QpaiDiag.FirstId[c] = 0;
			}
			if (cz->Count <= 1 && inv && inv->Data && inv->Count > 1)
			{
				if (SetEngineFString(cz, inv->Data, inv->Count) &&
					SetEngineFString(reinterpret_cast<void*>(rec + 0x10u), inv->Data, inv->Count))
					++s_QpaiDiag.Fixed;
			}
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

// exe+0x12CC940: FriendsManager::FindFriendAccount(fm, rec) -> merged record|0
// exe+0x1300030: QueryExternalCommunicationPermissionsOnInvite(pm, acct, 1)
// When the GetAccounts task reports success with ZERO parsed records the
// native loop is skipped entirely and the invite dies silently. Synthesize
// the inviter's FSheikPlayerAccount from the pending-invite fields and run
// the native continuation ourselves so WithAccountInfo still broadcasts.
using FnQpaiMerge = void*(__fastcall*)(void* fm, void* rec);
using FnQpaiPerm = void(__fastcall*)(void* pm, void* acct, char reason);

static void QpaiContinueLeaf(void* pm, const wchar_t* name, int nameLen)
{
	__try
	{
		struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
		static bool s_Init = false;
		static uint8_t s_Rec[0x2f0];
		if (!s_Init) { memset(s_Rec, 0, sizeof(s_Rec)); s_Init = true; }
		auto* inv = reinterpret_cast<FSL*>(reinterpret_cast<uint8_t*>(pm) + 0x978);
		if (!inv->Data || inv->Count <= 1) return;
		SetEngineFString(s_Rec + 0x10, inv->Data, inv->Count);  // CozmoId
		SetEngineFString(s_Rec + 0x30, inv->Data, inv->Count);  // Cozmo.CozmoId
		SetEngineFString(s_Rec + 0x40, inv->Data, inv->Count);  // Cozmo.EOSId
		SetEngineFString(s_Rec + 0x50, inv->Data, inv->Count);  // Cozmo.EOSProductId
		SetEngineFString(s_Rec + 0x60, inv->Data, inv->Count);  // Cozmo.DevId
		SetEngineFString(s_Rec + 0x70, name, nameLen);          // Cozmo.DevName
		s_Rec[0x80] = 0;                                        // EAS.Service = EOS
		SetEngineFString(s_Rec + 0x88, inv->Data, inv->Count);  // EAS.AccountId
		SetEngineFString(s_Rec + 0x98, name, nameLen);          // EAS.DisplayName
		s_Rec[0xB8] = 1;                                        // EAS.bValid
		SetEngineFString(s_Rec + 0x180, L"WIN", 4);             // Presence.CurrentPlatform
		s_Rec[0x190] = 1;                                       // Presence.bIsOnline
		s_Rec[0x192] = 1;                                       // Presence.Location = Frontend
		s_Rec[0x193] = 1;                                       // Presence.bValid

		uint8_t* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
		// FUN_141300030 does its own fm lookup internally (FUN_1412cc940) and
		// broadcasts that record when found — EnsureFmAccounts keeps fm+0xa8
		// populated so the merge resolves our record either way.
		reinterpret_cast<FnQpaiPerm>(exe + 0x1300030)(pm, s_Rec, (char)1);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

static std::wstring LookupFriendName(const std::wstring& id); // defined with the roster

using FnHandleQPAIC = void(__fastcall*)(void* ctx, void* results, char success);
static FnHandleQPAIC g_OrigHandleQPAIC = nullptr;

static void __fastcall Hook_HandleQPAIC(void* ctx, void* results, char success)
{
	QpaiInspectLeaf(ctx, results, success);
	char msg[384];
	snprintf(msg, sizeof(msg),
		"HandleQPMAIC: success=%d reason=%d results=%d inviter='%ls' party='%ls' firstId='%ls' fixed=%d",
		(int)(unsigned char)success, (int)(unsigned char)s_QpaiDiag.Reason,
		s_QpaiDiag.Count, s_QpaiDiag.InviterId, s_QpaiDiag.PartyId,
		s_QpaiDiag.FirstId, s_QpaiDiag.Fixed);
	Say(msg);
	// Record the incoming invite so InjectBackendFriends can re-stamp
	// entry.PartyInvitation instead of letting a roster refresh wipe it.
	if (success && s_QpaiDiag.Reason == 1 && s_QpaiDiag.InviterId[0])
	{
		PendingInvite pi;
		pi.From = s_QpaiDiag.InviterId;
		pi.Party = s_QpaiDiag.PartyId;
		pi.Ts = s_QpaiDiag.InviteTs;
		pi.AtMs = GetTickCount64();
		bool dup = false;
		for (auto& p : s_PendingInvites) if (p.From == pi.From) { p = pi; dup = true; }
		if (!dup) s_PendingInvites.push_back(std::move(pi));
		++s_PendingInvitesGen;
		// The pm+0x2c8 broadcast only reaches the PartySystem when its invite
		// binding is live - in-party states route display to the roster badge
		// (Social menu only). Arm a deferred slot-prompt drive so the incoming
		// invite surfaces regardless of which screen is up.
		s_InvitePromptAt = GetTickCount64() + 700;
	}
	// Empty results = native loop skipped; synthesize the inviter record and
	// run the continuation (friends-merge + permission-check/broadcast).
	if (success && s_QpaiDiag.Reason == 1 && s_QpaiDiag.Count == 0 && s_QpaiDiag.InviterId[0])
	{
		std::wstring name = LookupFriendName(s_QpaiDiag.InviterId);
		if (name.empty()) name = s_QpaiDiag.InviterId;
		QpaiContinueLeaf(ctx ? *reinterpret_cast<void**>(ctx) : nullptr,
			name.c_str(), (int)name.size() + 1);
		Say("HandleQPMAIC: empty results -> synthesized inviter record, ran permission check");
	}
	if (g_OrigHandleQPAIC) g_OrigHandleQPAIC(ctx, results, success);
}

// exe+0x12FB1D0 FindParty_Internal request layout:
//   +0x00 pm, +0x08 FString searchParam, +0x28 partyType, +0x2a join flag.
// Accepting a Cozmo invite runs a party-id session search through
// FOnlineSessionEOS::FindLobbySession — the private backend has no EOS
// lobbies, so the search always fails, HandleFindTaskComplete broadcasts the
// failure (GN-00-1), and the native join task (exe+0x1318F90) never queues.
// Record rv-party-* find requests so the completion-thunk hook can run the
// join continuation itself when the EOS search comes back empty.
struct PendingFindJoin { void* Pm; std::wstring PartyId; char Flag; };
static std::list<PendingFindJoin> s_PendingFindJoins;

using FnFindPartyInternal = void(__fastcall*)(void* req, char a2, char a3);
static FnFindPartyInternal g_OrigFindParty = nullptr;

static int FindProbeLeaf(void* req, void** pmOut, char* flagOut)
{
	int isRv = 0;
	__try
	{
		struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
		FSL* param = reinterpret_cast<FSL*>(reinterpret_cast<uint8_t*>(req) + 0x8);
		if (param->Data && param->Count > 9 && param->Count <= 96 &&
			memcmp(param->Data, L"rv-party-", 9 * sizeof(wchar_t)) == 0)
		{
			isRv = 1;
			*pmOut = *reinterpret_cast<void**>(req);
			*flagOut = *reinterpret_cast<char*>(reinterpret_cast<uint8_t*>(req) + 0x2a);
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { isRv = 0; }
	return isRv;
}

static void FindRecordLeaf(void* req)
{
	void* pm = nullptr;
	char flag = 0;
	if (!FindProbeLeaf(req, &pm, &flag) || !pm) return;
	struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
	FSL* param = reinterpret_cast<FSL*>(reinterpret_cast<uint8_t*>(req) + 0x8);
	if (!param->Data) return;
	PendingFindJoin pj;
	pj.Pm = pm;
	pj.PartyId.assign(param->Data, param->Count - 1);
	pj.Flag = flag;
	for (auto& p : s_PendingFindJoins)
		if (p.Pm == pj.Pm) { p = pj; return; }
	s_PendingFindJoins.push_back(std::move(pj));
	Say("FindParty_Internal: rv-party find recorded for join continuation");
}

static void __fastcall Hook_FindPartyInternal(void* req, char a2, char a3)
{
	FindRecordLeaf(req);
	if (g_OrigFindParty) g_OrigFindParty(req, a2, a3);
}

// exe+0x1312510: Task_FindParty completion thunk — logs
// "HandleFindTaskComplete: Successful: %d" then calls HandleFindTaskComplete
// (exe+0x1331700). When the find failed and it was a recorded rv-party-*
// search, queue the native join continuation with the recorded party id,
// broadcast the success delegates, and replicate the failure path's pm
// cleanup instead of letting GN-00-1 surface.
using FnFindCompleteThunk = void(__fastcall*)(void* pm, void** taskPair);
static FnFindCompleteThunk g_OrigFindCompleteThunk = nullptr;
using FnQueueJoin = void(__fastcall*)(void* pm, void* partyIdFS, char flag, void* arr);
using FnBroadcastBool = void(__fastcall*)(void* delegate, void* value);
using FnBroadcastChar = void(__fastcall*)(void* delegate, char value);
using FnPumpTasks = void(__fastcall*)(void* pm);
using FnReset748 = void(__fastcall*)(void* p, int v);
using FnEngFree = void(__fastcall*)(void* p);

// HandleJoinTaskComplete (exe+0x1312800) verifies the user actually joined
// each party type after a "successful" join task via CheckIfSessionExists
// (exe+0x12FA6C0), which resolves the session through the EOS session
// interface. With no EOS backend the checks fail, the handler logs
// "found some stale party data" and leaves the Cozmo party it just joined
// (GN-00-1). While a patched join is in flight, report the check as found
// so the cleanup skips the Cozmo leave; the platform-party check
// (pm+0x58 == null) still queues a type-2 leave, which is a no-op.
static ULONGLONG s_JoinFixUntil = 0;
using FnCheckSession = void(__fastcall*)(void* a1, void* a2, int a3, void* partyIdFs, uint8_t* foundOut);
static FnCheckSession g_OrigCheckSession = nullptr;

static void __fastcall Hook_CheckSession(void* a1, void* a2, int a3, void* partyIdFs, uint8_t* foundOut)
{
	if (foundOut && GetTickCount64() < s_JoinFixUntil)
	{
		*foundOut = 1;
		Say("CheckIfSessionExists: forced found=1 during patched join");
		return;
	}
	if (g_OrigCheckSession) g_OrigCheckSession(a1, a2, a3, partyIdFs, foundOut);
}

static void __fastcall CozmoNoopErrCb(void* ctx, void* err) {}

// JoinParty_Internal with zero search results queues the pre-join leave with
// bToLeaveCozmoParty=0, so the local client is still inside its solo Cozmo
// party and Cozmo::Party::JoinParty refuses with "Cannot Join. Already in
// Party" (Cozmo.dll local state — never reaches the wire). Leave explicitly
// first: the /party socket is ordered, so leave_party lands before the
// queued task's join_party; the backend drops the solo party either way.
using FnCozIsIn = bool(*)();
using FnCozLeave = bool(*)(void* cb, void* ctx, void* errOut);
using FnCozReset = void(*)();
static FnCozIsIn s_CozIsIn = nullptr;
static FnCozLeave s_CozLeave = nullptr;
static FnCozReset s_CozReset = nullptr;
static bool s_CozResolved = false;

static void ResolveCozmoPartyFns()
{
	if (s_CozResolved) return;
	HMODULE cozmo = GetModuleHandleW(L"Cozmo.dll");
	if (!cozmo) return;
	s_CozIsIn = reinterpret_cast<FnCozIsIn>(
		GetProcAddress(cozmo, "?IsInParty@Party@Cozmo@@YA_NXZ"));
	s_CozLeave = reinterpret_cast<FnCozLeave>(
		GetProcAddress(cozmo, "?LeaveParty@Party@Cozmo@@YA_NP6AXPEAXAEBUErrorData@@@Z0AEAU3@@Z"));
	s_CozReset = reinterpret_cast<FnCozReset>(
		GetProcAddress(cozmo, "?ResetState@Party@Cozmo@@YAXXZ"));
	s_CozResolved = s_CozIsIn && s_CozLeave && s_CozReset;
}

static bool CozmoNotInPartyLeaf()
{
	ResolveCozmoPartyFns();
	return s_CozIsIn && !s_CozIsIn();
}

static bool CozmoLeaveCurrentPartyLeaf()
{
	__try
	{
		if (!s_CozIsIn || !s_CozIsIn()) return false;
		bool left = false;
		if (s_CozLeave)
		{
			uint8_t err[512];
			memset(err, 0, sizeof(err));
			left = s_CozLeave(&CozmoNoopErrCb, nullptr, err);
		}
		// LeaveParty may only clear local membership on the socket ack; the
		// queued join task can beat it. Force-clear if still flagged.
		if (s_CozIsIn() && s_CozReset) { s_CozReset(); left = true; }
		return left;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void FindJoinLeaf(void* pm, const wchar_t* partyId, int partyIdLen, char flag, void** taskPair)
{
	__try
	{
		struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
		uint8_t* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
		// Native join task: (pm, &partyIdFString, flag, &arr{ptr,count}).
		// FUN_141318f90 copies the FString via the engine allocator, so a
		// stack FString borrowing the recorded buffer is safe here.
		FSL idFs;
		idFs.Data = const_cast<wchar_t*>(partyId);
		idFs.Count = partyIdLen;
		idFs.Max = partyIdLen;
		struct { void* Data; int32_t Count; int32_t Max; } arr = {};
		reinterpret_cast<FnQueueJoin>(exe + 0x1318f90)(pm, &idFs, flag, &arr);
		s_JoinFixUntil = GetTickCount64() + 30000;
		// pm state the success path leaves behind
		*reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(pm) + 0x9d8) = nullptr;
		*reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(pm) + 0xaa9) = 0;
		reinterpret_cast<FnReset748>(exe + 0xb9c840)(reinterpret_cast<uint8_t*>(pm) + 0x748, 0);
		const int kTriple[3] = { 0x978, 0x988, 0x998 };
		for (int i = 0; i < 3; ++i)
		{
			FSL* fs = reinterpret_cast<FSL*>(reinterpret_cast<uint8_t*>(pm) + kTriple[i]);
			if (fs->Data) reinterpret_cast<FnEngFree>(exe + 0x15676c0)(fs->Data);
			fs->Data = nullptr; fs->Count = 0; fs->Max = 0;
		}
		char one = 1;
		reinterpret_cast<FnBroadcastBool>(exe + 0x8e0080)(reinterpret_cast<uint8_t*>(pm) + 0x1d8, &one);
		reinterpret_cast<FnBroadcastChar>(exe + 0xb0aff0)(reinterpret_cast<uint8_t*>(pm) + 0x1e8, one);
		reinterpret_cast<FnPumpTasks>(exe + 0x1331f50)(pm);
		// Thunk tail: release the caller's shared-ptr control block once.
		void* rc = taskPair ? taskPair[1] : nullptr;
		if (rc)
		{
			int* strong = reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(rc) + 8);
			if (--*strong == 0)
			{
				(**reinterpret_cast<void(__fastcall***)(void*)>(rc))(rc);
				int* weak = reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(rc) + 0xc);
				if (--*weak == 0)
					(*reinterpret_cast<void(__fastcall**)(void*, int)>(*reinterpret_cast<void***>(rc) + 1))(rc, 1);
			}
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void __fastcall Hook_FindCompleteThunk(void* pm, void** taskPair)
{
	uint8_t* task = taskPair ? reinterpret_cast<uint8_t*>(taskPair[0]) : nullptr;
	bool failed = task && *reinterpret_cast<char*>(task + 0x32) == 0;
	PendingFindJoin* pj = nullptr;
	for (auto& p : s_PendingFindJoins)
		if (p.Pm == pm) { pj = &p; break; }
	if (!failed || !pj)
	{
		if (!failed)
			for (auto it = s_PendingFindJoins.begin(); it != s_PendingFindJoins.end();)
				it = (it->Pm == pm) ? s_PendingFindJoins.erase(it) : ++it;
		if (g_OrigFindCompleteThunk) g_OrigFindCompleteThunk(pm, taskPair);
		return;
	}
	Say("FindCompleteThunk: rv-party find failed -> queuing native Cozmo join instead");
	ResolveCozmoPartyFns();
	if (CozmoLeaveCurrentPartyLeaf())
		Say("FindCompleteThunk: left solo Cozmo party before join");
	wchar_t buf[96];
	wcsncpy_s(buf, pj->PartyId.c_str(), _countof(buf) - 1);
	char flag = pj->Flag;
	for (auto it = s_PendingFindJoins.begin(); it != s_PendingFindJoins.end();)
		it = (it->Pm == pm) ? s_PendingFindJoins.erase(it) : ++it;
	FindJoinLeaf(pm, buf, (int)wcslen(buf) + 1, flag, taskPair);
}

// exe+0x12F8E00: USheikPartyManager::InviteToCozmoParty_Internal(ctx, char, char).
// A solo auto-party reads as a joined group (pm+0x9d8 set, +0x9e1==2), so
// retail's leave-current-group preamble queues a LeaveParty task on EVERY
// invite -> the inviter sees a "left party" toast and their solo party
// churns for nothing (the invite then keys to the re-created solo party
// anyway). A solo player has no real group to leave: mask the joined flag
// for the duration of the call so the invite task runs directly, then
// restore it. Real multi-member parties keep the native leave-first path.
using FnInviteInternal = void(__fastcall*)(void* ctx, char a2, char a3);
static FnInviteInternal g_OrigInviteInternal = nullptr;

// NOTE: an earlier build hooked the primary-EOS-account check
// (exe+0x1315090) to suppress the leave+create chain when pm+0x9d8 was NULL.
// That was wrong: +0x9d8==0 means the manager never bound a party, and the
// leave->create->invite chain is what binds it - skipping it made the invite
// task fail with "No active party for Cozmo invites". Only the bound-solo
// case (+0x9d8 set, +0x9e1==2) is safe to skip, and InviteMaskLeaf covers it.
static bool InviteMaskLeaf(uint8_t* pm, char* savedOut)
{
	__try
	{
		char* state = reinterpret_cast<char*>(pm + 0x9e1);
		if (*reinterpret_cast<void**>(pm + 0x9d8) && *state == '\x02')
		{
			*savedOut = *state;
			*state = 1;
			return true;
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
	return false;
}

static void InviteUnmaskLeaf(uint8_t* pm, char saved)
{
	__try
	{
		char* state = reinterpret_cast<char*>(pm + 0x9e1);
		if (*state == '\x01') *state = saved;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

static int SetInviteReadyLeaf(uint8_t* pm); // defined near TryArmInviteEvents

static void __fastcall Hook_InviteInternal(void* ctx, char a2, char a3)
{
	uint8_t* pm = ctx ? *reinterpret_cast<uint8_t**>(ctx) : nullptr;
	// Arm on demand: the tick keeps +0xaaa set, but a pm recreate or a click
	// inside the gap would otherwise hit the silent "not ready" early-return.
	// The leaf reads +0xaaa under SEH and no-ops when already armed.
	if (pm && SetInviteReadyLeaf(pm) == 1)
		Say("invite events: armed ready-to-handle flag on invite click");
	const bool solo = CozmoPartyMemberCount() <= 1;
	char saved = 0;
	const bool masked = pm && solo && InviteMaskLeaf(pm, &saved);
	if (masked) Say("InviteToCozmoParty: solo party - leave-first suppressed");
	if (g_OrigInviteInternal) g_OrigInviteInternal(ctx, a2, a3);
	if (masked) InviteUnmaskLeaf(pm, saved);
}

// USheikBlueprintStatics::HasUserPrivilege's NATIVE implementation (exe+0x13D1520) takes the
// privilege byte in cl and answers from a TMap the dead platform service used to fill - it is
// never populated here, so every privilege reads false.
//
// Patching the UFunction's Func slot only ever caught ProcessEvent callers; Blueprint reaches
// the native directly, which is why our own probes read CrossPlay=YES (our stub) while the game
// read no (the platform). Hooking the implementation catches BOTH paths - the same fix as
// IsLocalPlayerPartyLeader above, which is what resolved the original GN-00-1.
//
// Only CrossPlay is answered. Multiplayer and Communications keep the platform's reply.
typedef bool(__fastcall* FnHasUserPrivilege)(unsigned char);
static FnHasUserPrivilege g_OrigHasUserPrivilegeNative = nullptr;
static bool __fastcall Hook_HasUserPrivilegeNative(unsigned char privilege)
{
	if (privilege == 1 /* ESheikUserPrivilege::CrossPlay */)
	{
		static int s_logged = 0;
		if (s_logged < 3) { ++s_logged; Say("CROSSPLAY native HasUserPrivilege(CrossPlay) -> true"); }
		return true;
	}
	return g_OrigHasUserPrivilegeNative ? g_OrigHasUserPrivilegeNative(privilege) : false;
}

static void InstallPartyTaskHooks()
{
	uint8_t* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
	struct { uint32_t rva; void* detour; FnStageWorkCompleted* orig; const char* name; } k[] = {
		{ 0x1352350, &Hook_EosWorkCompleted, &g_OrigEosWorkCompleted, "EOSWorkCompleted" },
		{ 0x1368200, &Hook_PlatformWorkCompleted, &g_OrigPlatformWorkCompleted, "PlatformWorkCompleted" },
	};
	for (auto& h : k)
	{
		uint8_t* target = exe + h.rva;
		char rvaBuf[16];
		snprintf(rvaBuf, sizeof(rvaBuf), "%x", h.rva);
		if (MH_CreateHook(target, h.detour, reinterpret_cast<void**>(h.orig)) == MH_OK &&
			MH_EnableHook(target) == MH_OK)
			Say(std::string("Task_CreateParty::") + h.name + " connected (exe+0x" + rvaBuf + ")");
		else
			Say(std::string("Task_CreateParty::") + h.name + " handler FAILED");
	}
	uint8_t* errTarget = exe + 0x12be7e0;
	if (MH_CreateHook(errTarget, &Hook_FillSheikError,
	                  reinterpret_cast<void**>(&g_OrigFillError)) == MH_OK &&
		MH_EnableHook(errTarget) == MH_OK)
		Say("FSheikError fill connected (exe+0x12be7e0)");
	else
		Say("FSheikError fill handler FAILED");

	uint8_t* leaderTarget = exe + 0x13180b0;
	if (MH_CreateHook(leaderTarget, &Hook_IsLocalPartyLeader,
	                  reinterpret_cast<void**>(&g_OrigIsLocalPartyLeader)) == MH_OK &&
		MH_EnableHook(leaderTarget) == MH_OK)
		Say("IsLocalPlayerPartyLeader connected -> Cozmo truth (exe+0x13180b0)");
	else
		Say("IsLocalPlayerPartyLeader handler FAILED");

	// The Restricted Matches crossplay gate - see Hook_HasUserPrivilegeNative.
	uint8_t* privTarget = exe + 0x13D1520;
	if (MH_CreateHook(privTarget, &Hook_HasUserPrivilegeNative,
	                  reinterpret_cast<void**>(&g_OrigHasUserPrivilegeNative)) == MH_OK &&
		MH_EnableHook(privTarget) == MH_OK)
		Say("HasUserPrivilege(CrossPlay) connected at the native impl (exe+0x13D1520)");
	else
		Say("HasUserPrivilege native handler FAILED");

	// exe+0x1426223 builds the "EncryptionToken=<id>?UseEAC=true" travel-URL
	// option. The token makes the client require DTLS; the DS has no Cozmo
	// match data to provision a matching PSK, so the handshake dies with
	// 'Alert: fatal handshake failure' -> black screen -> 60s timeout.
	// A tokenless browse is accepted natively ('Welcomed by server', map
	// loads). No-op'ing the builder crashes (BEX64 at OnMatchmakingComplete -
	// it does more than append the option), so instead the token getter it
	// calls (exe+0x13CAA60) is hooked to return an empty FString; the builder
	// then takes its own empty-token path and appends neither option.
	uint8_t* tokenTarget = exe + 0x13CAA60;
	if (MH_CreateHook(tokenTarget, &Hook_GetEncryptionToken, nullptr) == MH_OK &&
		MH_EnableHook(tokenTarget) == MH_OK)
		Say("EncryptionToken getter connected -> empty (exe+0x13CAA60)");
	else
		Say("EncryptionToken getter handler FAILED");

	// Party team assignment (issue #2, PARTY_TEAMS_HANDOFF.md): inject
	// ?PartyId=/?PartySize=/?PartyLeader= into native matchmaking travel so
	// the DS can group connections into teams.
	uint8_t* travelSinkTarget = exe + 0x30B90D0;
	if (MH_CreateHook(travelSinkTarget, &Hook_TravelOptionsSink,
	                  reinterpret_cast<void**>(&g_OrigTravelSink)) == MH_OK &&
		MH_EnableHook(travelSinkTarget) == MH_OK)
		Say("Travel-URL options sink connected (exe+0x30B90D0)");
	else
		Say("Travel-URL options sink handler FAILED");

	uint8_t* authCodeTarget = exe + 0xBE3FC0;
	if (MH_CreateHook(authCodeTarget, &Hook_SheikAuthCode,
	                  reinterpret_cast<void**>(&g_OrigSheikAuthCode)) == MH_OK &&
		MH_EnableHook(authCodeTarget) == MH_OK)
		Say("GetPlatformAuthCode connected -> local token (exe+0xBE3FC0)");
	else
		Say("GetPlatformAuthCode handler FAILED");

	// Full dump on the GC crash (see GcCrashFullDumpVeh) - test clients only, and only
	// when the instruction at the crash site matches this build (mov edx,[rcx+rdx*8+8]).
	if (TestArg(L"-RVTestKeeper"))
	{
		static const uint8_t kGcCrashInsn[] = { 0x8B, 0x54, 0xD1, 0x08 };
		if (memcmp(exe + 0x172D671, kGcCrashInsn, sizeof(kGcCrashInsn)) == 0)
		{
			g_GcCrashSite = reinterpret_cast<uintptr_t>(exe + 0x172D671);
			AddVectoredExceptionHandler(1, &GcCrashFullDumpVeh);
			Say("GC crash full-dump catcher armed (exe+0x172D671, test client)");
		}
	}

	// Crash guard for the team pawn update (see Hook_TeamPawnUpdate). Only when the
	// prologue matches this build - a different exe must never get a mid-function hook.
	uint8_t* teamPawnTarget = exe + 0x128D720;
	static const uint8_t kTeamPawnPrologue[] = { 0x40, 0x55, 0x53, 0x57, 0x41, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0xC8 };
	if (memcmp(teamPawnTarget, kTeamPawnPrologue, sizeof(kTeamPawnPrologue)) == 0 &&
		MH_CreateHook(teamPawnTarget, &Hook_TeamPawnUpdate, reinterpret_cast<void**>(&g_OrigTeamPawnUpdate)) == MH_OK &&
		MH_EnableHook(teamPawnTarget) == MH_OK)
		Say("Team pawn update guarded (exe+0x128D720)");
	else
		Say("Team pawn update guard NOT installed (prologue mismatch or handler failed)");

	uint8_t* eosLoginTarget = exe + 0x129CF40;
	if (MH_CreateHook(eosLoginTarget, &Hook_IsLoggedIntoEOS, nullptr) == MH_OK &&
		MH_EnableHook(eosLoginTarget) == MH_OK)
		Say("IsLoggedIntoEOS check connected -> true (exe+0x129CF40)");
	else
		Say("IsLoggedIntoEOS handler FAILED");

	uint8_t* sheikLoginTarget = exe + 0x129CE70;
	if (MH_CreateHook(sheikLoginTarget, &Hook_IsLoggedIntoSheik, nullptr) == MH_OK &&
		MH_EnableHook(sheikLoginTarget) == MH_OK)
		Say("IsLoggedIntoSheik check connected -> true (exe+0x129CE70)");
	else
		Say("IsLoggedIntoSheik handler FAILED");

	uint8_t* qpaicTarget = exe + 0x12F9620;
	if (MH_CreateHook(qpaicTarget, &Hook_HandleQPAIC,
	                  reinterpret_cast<void**>(&g_OrigHandleQPAIC)) == MH_OK &&
		MH_EnableHook(qpaicTarget) == MH_OK)
		Say("HandleQueryPartyMemberAccountInfoComplete connected (exe+0x12F9620)");
	else
		Say("HandleQPMAIC handler FAILED");

	uint8_t* findThunkTarget = exe + 0x1312510;
	if (MH_CreateHook(findThunkTarget, &Hook_FindCompleteThunk,
	                  reinterpret_cast<void**>(&g_OrigFindCompleteThunk)) == MH_OK &&
		MH_EnableHook(findThunkTarget) == MH_OK)
		Say("FindCompleteThunk connected (exe+0x1312510)");
	else
		Say("FindCompleteThunk handler FAILED");

	uint8_t* findPartyTarget = exe + 0x12FB1D0;
	if (MH_CreateHook(findPartyTarget, &Hook_FindPartyInternal,
	                  reinterpret_cast<void**>(&g_OrigFindParty)) == MH_OK &&
		MH_EnableHook(findPartyTarget) == MH_OK)
		Say("FindParty_Internal connected (exe+0x12FB1D0)");
	else
		Say("FindParty_Internal handler FAILED");

	uint8_t* checkSessionTarget = exe + 0x12FA6C0;
	if (MH_CreateHook(checkSessionTarget, &Hook_CheckSession,
	                  reinterpret_cast<void**>(&g_OrigCheckSession)) == MH_OK &&
		MH_EnableHook(checkSessionTarget) == MH_OK)
		Say("CheckIfSessionExists connected (exe+0x12FA6C0)");
	else
		Say("CheckIfSessionExists handler FAILED");

	uint8_t* inviteTarget = exe + 0x12F8E00;
	if (MH_CreateHook(inviteTarget, &Hook_InviteInternal,
	                  reinterpret_cast<void**>(&g_OrigInviteInternal)) == MH_OK &&
		MH_EnableHook(inviteTarget) == MH_OK)
		Say("InviteToCozmoParty_Internal connected (exe+0x12F8E00)");
	else
		Say("InviteToCozmoParty_Internal handler FAILED");

	// Native frontend-kick paths (quit-match -> party leave + SheikEntry
	// travel -> TS-11-1). Guarded: swallowed only while the frontend is
	// resident, passed through otherwise.
	uint8_t* kickTarget = exe + 0x1319470;
	if (MH_CreateHook(kickTarget, &Hook_EntryTravelUncond,
	                  reinterpret_cast<void**>(&g_OrigEntryTravel)) == MH_OK &&
		MH_EnableHook(kickTarget) == MH_OK)
		Say("FrontendToEntry kick connected (exe+0x1319470)");
	else
		Say("FrontendToEntry kick handler FAILED");

	uint8_t* kickCondTarget = exe + 0x12c9d10;
	if (MH_CreateHook(kickCondTarget, &Hook_EntryTravelCond,
	                  reinterpret_cast<void**>(&g_OrigEntryTravelCond)) == MH_OK &&
		MH_EnableHook(kickCondTarget) == MH_OK)
		Say("FrontendToEntry cond-kick connected (exe+0x12c9d10)");
	else
		Say("FrontendToEntry cond-kick handler FAILED");
}

// ---------------------------------------------------------------------------
// Native party callback registration (from CozmoBypass.cpp â€” unchanged).
// The game ships an init fn at exe+0xC3C010 that registers its party-event
// callbacks into Cozmo.dll's callback table (joined-callback slot at
// Cozmo.dll+0x42B088). Without it, socket pushes never reach
// USheikPartyManager. Signature-verified before calling.
// ---------------------------------------------------------------------------
using FnNativePartyInit = void(__cdecl*)(void*, void*, void*, void*, void*, void*, void*, void*, void*, void*, void*);

static int EnsureNativePartyCallbacks()
{
	__try
	{
		auto* game = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
		auto* cozmo = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"Cozmo.dll"));
		if (!game || !cozmo) return 0;
		const auto partyInit = GetProcAddress(reinterpret_cast<HMODULE>(cozmo),
			"?Init@Party@Cozmo@@YAXP6AXPEB_W0PEBUPlayerAttribute@12@_KPEAX@Z3P6AX0012PEAUJoinRequestedResponse@12@3@Z3P6AX03@Z3P6AXAEBUInvitation@12@3@Z3737343P6AX003@Z3P6AX003@Z3P6AX3@Z3P6AXAEBVPartyGameConnectionInfoReceivedEvent@model@cozmo@@3@Z3@Z");
		const unsigned char signature[] = { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10,
			0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x81, 0xec, 0xb0, 0x00, 0x00, 0x00 };
		if (reinterpret_cast<unsigned char*>(partyInit) != cozmo + 0xc6a00 ||
			memcmp(game + 0xc3c010, signature, sizeof(signature)) != 0)
			return -1; // unsupported binary â€” do NOT call into it
		auto initialize = reinterpret_cast<FnNativePartyInit>(game + 0xc3c010);
		auto* joinedCallback = reinterpret_cast<void**>(cozmo + 0x42b088);
		if (*joinedCallback) return 1; // already registered
		initialize(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
		return *joinedCallback ? 2 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// ---------------------------------------------------------------------------
// Native friends callback registration â€” sibling of the party registrar.
// Retail registers both in one init block: exe+0xBE5BF9 calls the party
// registrar (exe+0xC3C010), then exe+0xBE5C05 calls the friends registrar
// (exe+0xC3BFA0) â€” both with all-null external args. Our guest-auth path
// never reaches that block, so the friends callback table
// (Cozmo.dll+0x42AF98..0x42AFD8, first slot +0x42AFB8) stays zeroed and any
// /friends socket push (friend_request_accepted, friends_list_updated, ...)
// dispatches through a NULL pointer -> EXCEPTION_ACCESS_VIOLATION at 0x0,
// which is exactly the dual-client crash after mutual friend seeding.
// Calling the registrar with nullptrs mirrors retail: it mixes in its three
// internal handlers (exe+0xC3EC90/0xC3EBD0/0xC3ED50) and self-guards on
// Cozmo initialization (early-returns until Cozmo::Init has run).
// ---------------------------------------------------------------------------
using FnNativeFriendsInit = void(__cdecl*)(void*, void*, void*);

static int EnsureNativeFriendsCallbacks()
{
	__try
	{
		auto* game = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
		auto* cozmo = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"Cozmo.dll"));
		if (!game || !cozmo) return 0;
		const auto friendsInit = GetProcAddress(reinterpret_cast<HMODULE>(cozmo),
			"?Init@Friends@Cozmo@@YAXP6AXPEB_WPEAX@Z121P6AX1@Z1@Z");
		const unsigned char signature[] = { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89,
			0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x30 };
		if (reinterpret_cast<unsigned char*>(friendsInit) != cozmo + 0x8a3f0 ||
			memcmp(game + 0xc3bfa0, signature, sizeof(signature)) != 0)
			return -1; // unsupported binary â€” do NOT call into it
		auto* firstCallback = reinterpret_cast<void**>(cozmo + 0x42afb8);
		if (*firstCallback) return 1; // already registered
		auto initialize = reinterpret_cast<FnNativeFriendsInit>(game + 0xc3bfa0);
		initialize(nullptr, nullptr, nullptr);
		return *firstCallback ? 2 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// ---------------------------------------------------------------------------
// Native GetLocalCozmoId leaf hook (exe RVA 0x13CB5E0).
// Every native local-id read resolves through the SHEIK OSS identity, which
// guest auth never registers with â€” callers got empty strings. Once guest
// auth yields a cozmo_id we serve it directly via an engine-allocated FString
// (GMalloc RVA 0x56D33E0: Malloc vtable +0x10, Free +0x30).
// ---------------------------------------------------------------------------
static uint64_t(__fastcall* g_OrigGetLocalCozmoId)(void* outFString) = nullptr;
static wchar_t s_LocalCozmoIdBuf[256] = {};
static int32_t s_LocalCozmoIdLen = 0;              // characters INCLUDING null
static std::atomic<bool> s_LocalCozmoIdReady{ false };

static void** GMallocPtr()
{
	return *reinterpret_cast<void***>(
		reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + 0x56d33e0);
}
static void* EngineAlloc(size_t bytes)
{
	void** gmalloc = GMallocPtr();
	if (!gmalloc || !*gmalloc) return nullptr;
	auto fn = *reinterpret_cast<void*(__fastcall**)(void*, size_t, uint32_t)>(
		reinterpret_cast<uint8_t*>(*gmalloc) + 0x10);
	return fn(gmalloc, bytes, 0);
}
static void EngineFree(void* ptr)
{
	void** gmalloc = GMallocPtr();
	if (!gmalloc || !*gmalloc || !ptr) return;
	auto fn = *reinterpret_cast<void(__fastcall**)(void*, void*)>(
		reinterpret_cast<uint8_t*>(*gmalloc) + 0x30);
	fn(gmalloc, ptr);
}

// Write an FString field with an engine-allocated buffer (the engine owns and
// may later free the field, so malloc'd memory is illegal here). SEH leaf.
// Non-static: the in-game Servers tab writes its chosen match config through
// this same engine-allocated FString path.
bool SetEngineFString(void* fstr, const wchar_t* text, int32_t len)
{
	__try
	{
		struct FStringLayout { wchar_t* Data; int32_t Count; int32_t Max; };
		auto* out = reinterpret_cast<FStringLayout*>(fstr);
		wchar_t* buf = static_cast<wchar_t*>(EngineAlloc(sizeof(wchar_t) * len));
		if (!buf) return false;
		memcpy(buf, text, sizeof(wchar_t) * len);
		wchar_t* old = out->Data;
		out->Data = buf;
		out->Count = len;
		out->Max = len;
		if (old) EngineFree(old);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool TryFillOutCozmoId(void* outFString)
{
	__try
	{
		struct FStringLayout { wchar_t* Data; int32_t Count; int32_t Max; };
		auto* out = reinterpret_cast<FStringLayout*>(outFString);
		wchar_t* buf = static_cast<wchar_t*>(EngineAlloc(sizeof(wchar_t) * s_LocalCozmoIdLen));
		if (!buf) return false;
		memcpy(buf, s_LocalCozmoIdBuf, sizeof(wchar_t) * s_LocalCozmoIdLen);
		wchar_t* old = out->Data;
		out->Data = buf;
		out->Count = s_LocalCozmoIdLen;
		out->Max = s_LocalCozmoIdLen;
		if (old) EngineFree(old);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static uint64_t __fastcall Hook_GetLocalCozmoId(void* outFString)
{
	if (s_LocalCozmoIdReady.load(std::memory_order_acquire) &&
		TryFillOutCozmoId(outFString))
		return 1;
	return g_OrigGetLocalCozmoId ? g_OrigGetLocalCozmoId(outFString) : 0;
}

static void InstallLocalCozmoIdHook()
{
	static bool s_Installed = false;
	if (s_Installed) return;
	s_Installed = true;
	uint8_t* target = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + 0x13cb5e0;
	if (MH_CreateHook(target, &Hook_GetLocalCozmoId,
	                  reinterpret_cast<LPVOID*>(&g_OrigGetLocalCozmoId)) == MH_OK &&
	    MH_EnableHook(target) == MH_OK)
		Say("Native GetLocalCozmoId connected (exe+0x13cb5e0)");
	else
		Say("Native GetLocalCozmoId handler FAILED");
}

static void CommitLocalCozmoId(const FString& id)
{
	if (!id.Data() || id.Count() <= 1) return;
	const int32_t len = id.Count() <= 255 ? id.Count() : 255;
	memcpy(s_LocalCozmoIdBuf, id.Data(), sizeof(wchar_t) * (len - 1));
	s_LocalCozmoIdBuf[len - 1] = L'\0';
	s_LocalCozmoIdLen = len;
	InstallLocalCozmoIdHook();
	s_LocalCozmoIdReady.store(true, std::memory_order_release);
	std::string narrow;
	for (int32_t i = 0; i + 1 < len; ++i)
		narrow += (s_LocalCozmoIdBuf[i] >= 32 && s_LocalCozmoIdBuf[i] < 127)
			? static_cast<char>(s_LocalCozmoIdBuf[i]) : '?';
	Say("Local CozmoId committed for native callers: '" + narrow + "'");
}

// ---------------------------------------------------------------------------
// Guest auth â€” retry forever: if the backend isn't up yet at launch, a cap
// would strand the player. 10s x3 then 60s backoff (same policy as the full
// client's TickNativeSession).
// ---------------------------------------------------------------------------
// __try cannot appear in a function holding C++ objects with destructors
// (C2712), so each SEH wrapper delegates to an inner function that owns them â€”
// same split the full client uses for CallCozmoInitHookGuarded.
static bool GuestAuthInner(const wchar_t* guestName)
{
	auto* accounts = UObject::FindObject<UObject>(
		"IGCozmoCommonAccounts IGCozmoCommon.Default__IGCozmoCommonAccounts");
	auto* fnAuth = UObject::FindObject<UFunction>(
		"Function IGCozmoCommon.IGCozmoCommonAccounts.AuthenticateGuestAsync");
	if (!accounts || !fnAuth) return false;
	UIGCozmoCommonAccounts_AuthenticateGuestAsync_Params params{};
	const std::wstring authName = GuestAuthName(guestName);
	params.UserName = FString(authName.c_str());
	accounts->ProcessEvent(fnAuth, &params);
	return params.ReturnValue;
}

static bool TryGuestAuth(const std::wstring& guestName)
{
	__try { return GuestAuthInner(guestName.c_str()); }
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// After auth lands, fetch the account info once per poll until the cozmo_id
// is populated, then commit it to the GetLocalCozmoId hook.
static void CommitCozmoIdInner()
{
	auto* acctObj = UObject::FindObject<UObject>(
		"IGCozmoCommonAccounts IGCozmoCommon.Default__IGCozmoCommonAccounts");
	auto* fnGetAcct = UObject::FindObject<UFunction>(
		"Function IGCozmoCommon.IGCozmoCommonAccounts.GetAccountInfo");
	if (!acctObj || !fnGetAcct) return;
	UIGCozmoCommonAccounts_GetAccountInfo_Params acctParams{};
	acctObj->ProcessEvent(fnGetAcct, &acctParams);
	if (acctParams.ReturnValue)
		CommitLocalCozmoId(acctParams.OutLoginInfo.CozmoId);
	for (FString* value : { &acctParams.OutLoginInfo.CozmoId, &acctParams.OutLoginInfo.UserName,
		&acctParams.OutLoginInfo.LoginSessionId, &acctParams.OutLoginInfo.LastLogin, &acctParams.ErrorString })
		if (value->Data()) EngineFree(value->Data());
}

static void TryCommitCozmoId()
{
	__try { CommitCozmoIdInner(); }
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Calls the ORIGINAL native GetLocalCozmoId (bypassing our hook's committed
// value) and logs what the native session/account chain actually produces.
// If this prints 'rv-u1' on its own, our hook is redundant; if it stays
// empty, the native chain never populated - which is what IsPartyLeader
// compares against.
static int ProbeNativeCozmoIdInner(wchar_t* out, int cap)
{
	struct FStringLayout { wchar_t* Data; int32_t Count; int32_t Max; } fs{};
	int n = 0;
	__try
	{
		g_OrigGetLocalCozmoId(&fs);
		for (; fs.Data && n + 1 < fs.Count && n < cap - 1; ++n)
			out[n] = (fs.Data[n] >= 32 && fs.Data[n] < 127) ? fs.Data[n] : L'?';
		if (fs.Data) EngineFree(fs.Data);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	out[n] = L'\0';
	return n;
}

static void ProbeNativeCozmoId()
{
	if (!g_OrigGetLocalCozmoId)
	{
		InstallLocalCozmoIdHook();
		if (!g_OrigGetLocalCozmoId) return;
	}
	wchar_t buf[256] = {};
	const int n = ProbeNativeCozmoIdInner(buf, 256);
	if (n < 0) { Say("native-id probe: FAULT"); return; }
	Say(std::string("native-id probe: '") +
		std::string(buf, buf + n) + "' len=" + std::to_string(n) +
		" committed=" + (s_LocalCozmoIdReady.load() ? "Y" : "N"));
}
static void DumpPartyState(const char* why); // defined below
static void DumpModeSelectionState(USheikMatchmakingCallbacks* mm,
	USheikGameInstance* gi, const FString& resolved); // defined below

// Publish the local name so outgoing party frames carry a real PlayerName â€”
// a live capture showed empty attributes without this native setter call.
// A party attribute loadout field is "real" only when its FName resolves to an
// actual entry - a ComparisonIndex of 0 is None, and this build's other nonzero
// sentinel resolves to the literal "-1" (same check as CharacterMenu.cpp's
// LoadoutHasRealData, duplicated here because the Patch project compiles this
// file standalone).
static bool PartyLoadoutNameIsReal(const FName& N)
{
	if (N.ComparisonIndex == 0) return false;
	const std::string s = N.GetName();
	return !s.empty() && s != "-1";
}

// Publish the local name so outgoing party frames carry a real PlayerName —
// a live capture showed empty attributes without this native setter call.
static bool PublishPartyAttributesInner(const wchar_t* guestName)
{
	auto* pm = FindLiveObject<USheikPartyManager>();
	if (!pm) return false;
	pm->UpdatePlayerAttributeData(FString(guestName),
		ESheikPlatformService::EpicOnlineServices,
		/*CloutLevel*/ 0, /*HotfixVersion*/ 0, /*PlayerSkill*/ 0,
		/*CrossPlaySettingEnabled*/ 1);

	// Seed the PM's stored attribute info (USheikPartyManager+0xAB0 =
	// FPlayerPartyAttributesInfo, Loadout at +0x20) with the local player's
	// ACTIVE loadout so the deferred SetPlayerAttributes flush emits the
	// Loadout_* keys remote clients feed to GetLoadoutFromAttributes when
	// dressing our lobby actor. UpdatePlayerAttributeData only writes the
	// scalar fields; the stored loadout otherwise stays empty and remote
	// clients render a default look. Struct assign deep-copies the FString/
	// TArray members through the game's own allocator, so the PM owns the
	// result (no borrowed pointers).
	auto pds = UObject::FindObjects<USheikPlayerData>();
	if (!pds.empty() && pds.back())
	{
		FCharacterLoadout active = pds.back()->GetActiveCharacterLoadoutBP();
		if (PartyLoadoutNameIsReal(active.BodyShapeId) ||
			PartyLoadoutNameIsReal(active.HeadShapeId) ||
			PartyLoadoutNameIsReal(active.SkinColorId) ||
			PartyLoadoutNameIsReal(active.EyeColorId) ||
			PartyLoadoutNameIsReal(active.EyebrowId))
		{
			auto* info = reinterpret_cast<FPlayerPartyAttributesInfo*>(
				reinterpret_cast<char*>(pm) + 0xAB0);
			info->Loadout = active;
		}
	}
	return true;
}

static bool PublishPartyAttributesGuarded(const wchar_t* guestName)
{
	__try { return PublishPartyAttributesInner(guestName); }
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void TryPublishPartyAttributes(const std::wstring& guestName)
{
	// Republish whenever party membership changes - the update_member_data the
	// flush emits only carries meaning once we're actually in a party, so a
	// publish that landed while still solo must be re-sent after joining, or
	// remote clients receive member_data with no attributes (and no Loadout_*).
	static int s_PublishedForCount = -1;
	const int members = (int)CozmoPartyMemberCount();
	if (s_PublishedForCount == members) return;
	if (PublishPartyAttributesGuarded(guestName.c_str()))
	{
		s_PublishedForCount = members;
		Say("Party attributes published via USheikPartyManager (members=" +
			std::to_string(members) + ")");
	}
}

static bool GuardedProcessEvent(UObject* obj, UFunction* fn, void* params); // defined below
static std::wstring LookupFriendName(const std::wstring& id);              // defined below
typedef void(__thiscall* ProcessEventFn)(UObject*, UFunction*, void*);      // real def below

// --- PartyUI.cpp ports (self-contained; the Patch project compiles this file
//     without the full-client sources) ---------------------------------------

// Walk a live object's class hierarchy for a UFunction by name - needed for
// widget BP functions that aren't in the SDK's C++ surface.
static UFunction* FindClassFunction(UObject* Obj, const char* Name)
{
	if (!Obj || !Obj->Class) return nullptr;
	for (UStruct* S = Obj->Class; S; S = S->SuperField)
		for (UField* F = S->Children; F; F = F->Next)
			if (F->IsA(UFunction::StaticClass()) && F->GetName() == Name)
				return static_cast<UFunction*>(F);
	return nullptr;
}

// UMG package objects aren't compiled into the Patch project (no
// UMG_Package.cpp), so UWidget methods/StaticClass() are unavailable. Resolve
// UClass objects lazily and read fields at their verified offsets instead:
//   UWidget::Visibility    @ +0xC3  (ESlateVisibility; 0 = Visible)
//   UPanelWidget::Slots    @ +0x108 (TArray<UPanelSlot*>)
//   UPanelSlot::Content    @ +0x30  (UWidget*)
//   UUserWidget::WidgetTree@ +0x1D8 / UWidgetTree::RootWidget @ +0x28
static UClass* UmgClass(const char* name)
{
	static std::unordered_map<std::string, UClass*> s_Cache;
	auto it = s_Cache.find(name);
	if (it != s_Cache.end()) return it->second;
	UClass* c = UObject::FindObject<UClass>(name);
	s_Cache[name] = c;
	return c;
}

static bool WidgetIsVisible(const UObject* w)
{
	__try { return reinterpret_cast<const uint8_t*>(w)[0xC3] == 0; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The menu that is actually on screen. FindLiveObject() can return a stale
// invisible USheikMainMenu (fresh instances spawn per frontend entry), which
// has no PartyCharacterTransforms and silently blocks the whole drive.
static USheikMainMenu* FindVisibleMainMenu()
{
	USheikMainMenu* fallback = nullptr;
	for (USheikMainMenu* m : UObject::FindObjects<USheikMainMenu>())
	{
		if (!m || m->GetName().find("Default__") != std::string::npos) continue;
		if (WidgetIsVisible(m)) return m;
		if (!fallback && m->PartyCharacterTransforms.Count() > 0) fallback = m;
	}
	return fallback;
}

// Find the live WBP_Sheik_PartySystem widget inside a main-menu widget tree
// (ported from PartyUI::FindPartySystemWidget, UMG-free).
static UWidget* FindChildWidgetByName(UWidget* Root, const char* Name)
{
	if (!Root) return nullptr;
	if (Root->GetName() == Name) return Root;
	if (Root->IsA(UmgClass("Class UMG.PanelWidget")))
	{
		// UPanelWidget::Slots @ +0x108 -> each slot's Content @ +0x30.
		auto* slots = reinterpret_cast<const TArray<UObject*>*>(
			reinterpret_cast<const uint8_t*>(Root) + 0x108);
		for (int32_t i = 0; i < slots->Count(); ++i)
		{
			UObject* slotObj = (*slots)[i];
			UWidget* child = slotObj
				? *reinterpret_cast<UWidget**>(
					reinterpret_cast<uint8_t*>(slotObj) + 0x30)
				: nullptr;
			if (UWidget* found = FindChildWidgetByName(child, Name))
				return found;
		}
	}
	else if (Root->IsA(UmgClass("Class UMG.UserWidget")))
	{
		// UUserWidget::WidgetTree @ +0x1D8 -> UWidgetTree::RootWidget @ +0x28.
		UObject* tree = *reinterpret_cast<UObject**>(
			reinterpret_cast<uint8_t*>(Root) + 0x1D8);
		UWidget* nestedRoot = tree
			? *reinterpret_cast<UWidget**>(
				reinterpret_cast<uint8_t*>(tree) + 0x28)
			: nullptr;
		if (nestedRoot && nestedRoot != Root)
			return FindChildWidgetByName(nestedRoot, Name);
	}
	return nullptr;
}

static UObject* FindPartySystemWidget(USheikMainMenu* Menu)
{
	if (!Menu || !Menu->WidgetTree || !Menu->WidgetTree->RootWidget)
		return nullptr;
	return FindChildWidgetByName(Menu->WidgetTree->RootWidget, "WBP_Sheik_PartySystem");
}

// Remote member cozmo ids = GetPartyMemberNames() minus our own id. The PM's
// list contains ids (live dump: Members=[rv-u3,rv-u2]).
static int CollectRemoteMemberIds(USheikPartyManager* pm, std::wstring ids[3])
{
	static UFunction* s_Fn = UObject::FindObject<UFunction>(
		"Function Sheik.SheikPartyManager.GetPartyMemberNames");
	if (!s_Fn) return 0;

	std::wstring localId;
	if (s_LocalCozmoIdReady.load(std::memory_order_acquire))
		localId.assign(s_LocalCozmoIdBuf,
			s_LocalCozmoIdLen > 0 ? s_LocalCozmoIdLen - 1 : 0);

	struct { TArray<FString> ReturnValue; } p{};
	pm->ProcessEvent(s_Fn, &p);
	int n = 0;
	for (int32_t i = 0; i < p.ReturnValue.Count() && n < 3; ++i)
	{
		const FString& s = p.ReturnValue[i];
		if (!s.Data() || s.Count() <= 1) continue;
		std::wstring id(s.Data(), s.Count() - 1);
		if (id == localId) continue;
		ids[n++] = id;
	}
	return n;
}

// --- Cozmo member attribute store -------------------------------------------
// UIGCozmoClientParty::GetPartyMembers returns the member records cozmo.dll
// built from player_joined / member_data_updated pushes. FPartyMemberInfo
// (0x90): PlayerId@0x00, MetaData@0x10, Team@0x20, RegionalLatencyMs TMap@0x30,
// Attributes (TArray<FMatchmakerPlayerAttribute>)@0x80 - the Loadout_* source
// the native slot populate feeds to GetLoadoutFromAttributes when dressing
// remote lobby actors.
// UIGCozmoClientParty is a UBlueprintFunctionLibrary - all statics, called on
// the class default object (same pattern as IGCozmoCommonAccounts).
static UObject* FindIGCozmoClientParty()
{
	static UObject* cdo = nullptr;
	static bool tried = false;
	if (!tried)
	{
		tried = true;
		cdo = UObject::FindObject<UObject>(
			"IGCozmoClientParty IGCozmoClient.Default__IGCozmoClientParty");
		if (!cdo)
			cdo = UObject::FindObject<UObject>("Default__IGCozmoClientParty");
		Say(std::string("cozmo-party CDO: ") + (cdo ? "resolved" : "UNRESOLVED"));
	}
	return cdo;
}

struct CozmoMemberView { std::wstring id; const FPartyMemberInfo* info; };

// Fills views[]; info pointers borrow the returned member array - valid until
// the caller EngineFree()s *bufOut (so drive first, free after).
static int FetchCozmoPartyMembers(CozmoMemberView views[4], void** bufOut)
{
	*bufOut = nullptr;
	UObject* party = FindIGCozmoClientParty();
	if (!party)
	{
		static bool loggedNoInst = false;
		if (!loggedNoInst) { loggedNoInst = true; Say("SURVEY cozmo: no IGCozmoClientParty instance"); }
		return 0;
	}
	static UFunction* fn = nullptr;
	static bool fnTried = false;
	if (!fnTried)
	{
		fnTried = true;
		fn = UObject::FindObject<UFunction>(
			"Function IGCozmoClient.IGCozmoClientParty.GetPartyMembers");
		if (!fn) fn = FindClassFunction(party, "GetPartyMembers");
		Say(std::string("SURVEY cozmo: GetPartyMembers fn=") +
			(fn ? "resolved" : "UNRESOLVED"));
	}
	if (!fn) return 0;
	UIGCozmoClientParty_GetPartyMembers_Params p{};
	p.bIncludeCurrentPlayer = true;
	if (!GuardedProcessEvent(party, fn, &p))
	{ Say("SURVEY cozmo: GetPartyMembers call faulted"); return 0; }
	static bool loggedCount = false;
	if (!loggedCount)
	{
		loggedCount = true;
		Say("SURVEY cozmo: GetPartyMembers raw count=" +
			std::to_string(p.ReturnValue.Count()));
	}
	if (!p.ReturnValue.Data()) return 0;
	*bufOut = p.ReturnValue.Data();
	int n = 0;
	for (int32_t i = 0; i < p.ReturnValue.Count() && n < 4; ++i)
	{
		const FPartyMemberInfo& m = p.ReturnValue[i];
		if (!m.PlayerId.Data() || m.PlayerId.Count() <= 1) continue;
		views[n].id.assign(m.PlayerId.Data(), m.PlayerId.Count() - 1);
		views[n].info = &m;
		++n;
	}
	return n;
}

static const FPartyMemberInfo* FindMemberView(const CozmoMemberView* views,
	int n, const std::wstring& id)
{
	for (int i = 0; i < n; ++i) if (views[i].id == id) return views[i].info;
	return nullptr;
}

// FNV over attribute name/value text - detects member_data_updated lands so
// the remote actor gets re-dressed once Loadout_* actually arrives (the data
// typically lands a beat after player_joined).
static uint64_t AttrFingerprint(const FPartyMemberInfo* m)
{
	if (!m) return 0;
	const auto& a = m->Attributes;
	if (!a.Data() || a.Count() <= 0) return 0;
	uint64_t h = 14695981039346656037ull;
	for (int32_t i = 0; i < a.Count(); ++i)
	{
		const FMatchmakerPlayerAttribute& e = a[i];
		const FString* strs[2] = { &e.AttributeName, &e.ValueAttributeString };
		for (const FString* s : strs)
			if (s->Data())
				for (int32_t c = 0; c < s->Count() && c < 48; ++c)
					h = (h ^ (uint64_t)s->Data()[c]) * 1099511628211ull;
	}
	return h;
}

// Cozmo.dll export (same one ProbeCozmoDll uses): const wchar_t* leader id.
static const wchar_t* CozmoPartyLeaderIdRaw()
{
	HMODULE cozmo = GetModuleHandleW(L"Cozmo.dll");
	if (!cozmo) return nullptr;
	auto fn = reinterpret_cast<const wchar_t*(__cdecl*)()>(GetProcAddress(cozmo,
		"?GetPartyLeaderId@Party@Cozmo@@YAPEB_WXZ"));
	if (!fn) return nullptr;
	__try { return fn(); }
	__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
static std::wstring CozmoPartyLeaderId()
{
	const wchar_t* s = CozmoPartyLeaderIdRaw();
	return s ? std::wstring(s) : L"";
}

static std::wstring LocalCozmoId()
{
	if (!s_LocalCozmoIdReady.load(std::memory_order_acquire)) return L"";
	return std::wstring(s_LocalCozmoIdBuf,
		s_LocalCozmoIdLen > 0 ? s_LocalCozmoIdLen - 1 : 0);
}

// WBP_Sheik_PartySlot_C fields (PROPDUMP-verified):
//   PlayerId FString@0x4E0, isLocalPlayer@0x4D9, IsPartyLeader@0x4DA,
//   CharacterCustomizer@0x550, PartyMemberInfo (0x90)@0x570,
//   PartyMemberPlatformService@0x900, ProductId FString@0x908.
// UpdatePlayerSlotWithAttributes has NO PlayerId param and never writes
// PlayerId@0x4E0 (verified: readback stays ''), and the Kick/Promote context
// menu handlers read these fields - so populate them directly with
// engine-allocated storage (the engine owns it after the write).
struct TArrayLayout { void* Data; int32_t Count; int32_t Max; };

// Deep-copies a MatchmakerPlayerAttribute TArray into fresh engine
// allocations - borrowed element/string pointers get freed by the engine ->
// heap corruption, so every FString gets its own EngineAlloc'd buffer.
static void CopyAttributeArray(void* dstArrRaw,
	const TArray<FMatchmakerPlayerAttribute>* src)
{
	auto* dstArr = reinterpret_cast<TArrayLayout*>(dstArrRaw);
	if (!src || !src->Data() || src->Count() <= 0)
	{
		if (dstArr->Data) EngineFree(dstArr->Data);
		dstArr->Data = nullptr; dstArr->Count = 0; dstArr->Max = 0;
		return;
	}
	const int32_t n = src->Count();
	auto* elems = static_cast<FMatchmakerPlayerAttribute*>(
		EngineAlloc(sizeof(FMatchmakerPlayerAttribute) * n));
	if (!elems) return;
	memset(elems, 0, sizeof(FMatchmakerPlayerAttribute) * n);
	for (int32_t i = 0; i < n; ++i)
	{
		const FMatchmakerPlayerAttribute& s = (*src)[i];
		SetEngineFString(&elems[i].AttributeType,
			s.AttributeType.Data() ? s.AttributeType.Data() : L"",
			s.AttributeType.Count() > 0 ? s.AttributeType.Count() : 1);
		SetEngineFString(&elems[i].ValueAttributeString,
			s.ValueAttributeString.Data() ? s.ValueAttributeString.Data() : L"",
			s.ValueAttributeString.Count() > 0 ? s.ValueAttributeString.Count() : 1);
		elems[i].ValueAttributeFloat = s.ValueAttributeFloat;
		SetEngineFString(&elems[i].AttributeName,
			s.AttributeName.Data() ? s.AttributeName.Data() : L"",
			s.AttributeName.Count() > 0 ? s.AttributeName.Count() : 1);
	}
	if (dstArr->Data) EngineFree(dstArr->Data); // outer block only; our
	// previous elements' inner strings leak a few bytes per roster change
	dstArr->Data = elems; dstArr->Count = n; dstArr->Max = n;
}

// Deep-copies one FPartyMemberInfo (0x90): PlayerId/MetaData/Team FStrings,
// RegionalLatencyMs TMap left zeroed (empty), Attributes array.
static void DeepCopyPartyMemberInfo(FPartyMemberInfo* dst,
	const FPartyMemberInfo* src)
{
	memset(dst, 0, sizeof(FPartyMemberInfo));
	if (!src) return;
	auto copyStr = [](FString* d, const FString& s)
	{
		SetEngineFString(d,
			s.Data() ? s.Data() : L"",
			s.Count() > 0 ? s.Count() : 1);
	};
	copyStr(&dst->PlayerId, src->PlayerId);
	copyStr(&dst->MetaData, src->MetaData);
	copyStr(&dst->Team, src->Team);
	CopyAttributeArray(&dst->Attributes, &src->Attributes);
}

static void WritePartySlotMember(UObject* slot, const std::wstring& memberId,
	const FPartyMemberInfo* info, bool isLeader)
{
	uint8_t* sb = reinterpret_cast<uint8_t*>(slot);
	const int32_t idLen = (int32_t)memberId.size() + 1;
	SetEngineFString(sb + 0x4E0, memberId.c_str(), idLen);
	SetEngineFString(sb + 0x908, memberId.c_str(), idLen);   // ProductId
	sb[0x4DA] = isLeader ? 1 : 0;
	DeepCopyPartyMemberInfo(reinterpret_cast<FPartyMemberInfo*>(sb + 0x570), info);
}

// The party-system widget keeps its own roster at MemberArray@0x568 -
// every zero-param populate handler (OnPartyPlayerJoined,
// OnPartyMemberDataUpdated, UpdatePlayerSlotWithAttributes,
// RefreshPartyMemberInfo, ShowPartyMember) iterates it. An empty array is
// why the widget knew NumMembers=2 yet showed nothing.
static void WritePartySystemMemberArray(uint8_t* sysBase,
	const CozmoMemberView* views, int n)
{
	auto* arr = reinterpret_cast<TArrayLayout*>(sysBase + 0x568);
	if (n <= 0)
	{
		arr->Count = 0;
		return;
	}
	auto* elems = static_cast<FPartyMemberInfo*>(
		EngineAlloc(sizeof(FPartyMemberInfo) * n));
	if (!elems) return;
	for (int i = 0; i < n; ++i)
	{
		DeepCopyPartyMemberInfo(&elems[i], views[i].info);
		// Store hasn't populated this member yet (join/leave transition) -
		// still give handlers a PlayerId to key on instead of an empty row.
		if (!views[i].info)
			SetEngineFString(&elems[i].PlayerId, views[i].id.c_str(),
				static_cast<int32_t>(views[i].id.size()) + 1);
	}
	if (arr->Data) EngineFree(arr->Data);
	arr->Data = elems; arr->Count = n; arr->Max = n;
}

// Zero-param BP handler on a slot or the party system - reads the fields
// populated above, never takes data through params (all dumps: num=0 size=0).
static void CallZeroParam(UObject* obj, const char* name)
{
	if (!obj) return;
	if (UFunction* fn = FindClassFunction(obj, name))
		GuardedProcessEvent(obj, fn, nullptr);
}

// The seated character is a real spawned ASheikUIActor held by the slot's
// customizer at +0x48 - SetModelVisible only gates the widget preview, so
// the actor itself must be hidden/unhidden (the teardown "cancel party"
// performs natively).
static void SetSlotActorHidden(UObject* slot, bool bHidden)
{
	if (!slot) return;
	UObject* cust = *reinterpret_cast<UObject**>(
		reinterpret_cast<uint8_t*>(slot) + 0x550);
	if (!cust) { Say("party-drive: hide actor - no customizer"); return; }
	const int32_t partySlot = *reinterpret_cast<int32_t*>(
		reinterpret_cast<uint8_t*>(cust) + 0x58);
	UObject* actor = *reinterpret_cast<UObject**>(
		reinterpret_cast<uint8_t*>(cust) + 0x48);
	if (!actor)
	{
		Say("party-drive: hide actor - cust partySlot=" +
			std::to_string(partySlot) + " has no Actor");
		return;
	}
	UFunction* fn = FindClassFunction(actor, "SetActorHiddenInGame");
	Say(std::string("party-drive: hide actor cust partySlot=") +
		std::to_string(partySlot) + " actor='" + actor->GetName() +
		"' class='" + actor->Class->GetName() + "' hidden=" +
		(bHidden ? "1" : "0") + " fn=" + (fn ? "1" : "0"));
	if (!fn) return;
	AActor_SetActorHiddenInGame_Params hp{};
	hp.bNewHidden = bHidden;
	GuardedProcessEvent(actor, fn, &hp);
}

// Dress the remote lobby actor with THIS member's own loadout: attributes ->
// PM::GetLoadoutFromAttributes -> customizer.SetBaseLoadout -> show.
// Bypasses the BP chain entirely so each member wears their actual outfit.
static void DressRemoteActor(UObject* slot, const FPartyMemberInfo* info,
	USheikPartyManager* pm)
{
	if (!slot || !info || !pm) return;
	UObject* cust = *reinterpret_cast<UObject**>(
		reinterpret_cast<uint8_t*>(slot) + 0x550);
	if (!cust) return;
	static UFunction* fnLoadout = UObject::FindObject<UFunction>(
		"Function Sheik.SheikPartyManager.GetLoadoutFromAttributes");
	if (!fnLoadout) return;
	USheikPartyManager_GetLoadoutFromAttributes_Params lp{};
	lp.AttributeList = info->Attributes;
	if (!GuardedProcessEvent(pm, fnLoadout, &lp)) return;
	if (UFunction* fn = FindClassFunction(cust, "SetBaseLoadout"))
	{
		USheikUIActorCustomizer_SetBaseLoadout_Params bp{};
		bp.InBaseLoadout = lp.OutLoadout;
		GuardedProcessEvent(cust, fn, &bp);
	}
	CallZeroParam(cust, "UpdateModel");
	if (UFunction* fn = FindClassFunction(cust, "SetModelVisible"))
	{
		USheikUIActorCustomizer_SetModelVisible_Params vp{ true, false };
		GuardedProcessEvent(cust, fn, &vp);
	}
	SetSlotActorHidden(slot, false);
	std::string id;
	if (info->PlayerId.Data())
		for (int i = 0; i < info->PlayerId.Count() - 1 && i < 48; ++i)
			id += (char)info->PlayerId.Data()[i];
	Say("party-drive: dressed remote actor id='" + id + "' body='" +
		lp.OutLoadout.BodyShapeId.GetName() + "' head='" +
		lp.OutLoadout.HeadShapeId.GetName() + "' accessories=" +
		std::to_string(lp.OutLoadout.Accessories.Count()));
}

// Hides the three remote slot widgets + their actors and clears the fields
// the native handlers read. Runs before every repopulate (handles member
// departure/reorder) and once when the party drops to solo - this is what
// removes the ghost actor left on the beach chair after a leader leaves.
static void ClearRemoteSlotWidget(UObject* slot)
{
	if (!slot) return;
	auto* sb = reinterpret_cast<uint8_t*>(slot);
	if (UObject* cust = *reinterpret_cast<UObject**>(sb + 0x550))
		if (UFunction* fn = FindClassFunction(cust, "SetModelVisible"))
		{
			USheikUIActorCustomizer_SetModelVisible_Params vp{ false, false };
			GuardedProcessEvent(cust, fn, &vp);
		}
	SetSlotActorHidden(slot, true);
	CallZeroParam(slot, "HidePlayerInfo");
	CallZeroParam(slot, "ClearPlayerId");
	CallZeroParam(slot, "ShowFriendInvitePrompt");
	SetEngineFString(sb + 0x4E0, L"", 1);
	SetEngineFString(sb + 0x570, L"", 1);
	sb[0x4DA] = 0;
}

static void ClearRemoteSlotWidgets(UObject* PartySystem)
{
	if (!PartySystem) return;
	auto* sysBase = reinterpret_cast<uint8_t*>(PartySystem);
	for (int i = 1; i <= 3; ++i)
	{
		UObject* slot = *reinterpret_cast<UObject**>(
			sysBase + 0x4C0 + (i - 1) * 8);
		if (!slot) continue;
		ClearRemoteSlotWidget(slot);
	}
	auto* arr = reinterpret_cast<TArrayLayout*>(sysBase + 0x568);
	arr->Count = 0;
	*reinterpret_cast<UObject**>(sysBase + 0x550) = nullptr; // LeaderSlot
	CallZeroParam(PartySystem, "OnPartyPlayerLeft");
	Say("party-drive: cleared remote slots");
}

// Per-tick ghost sweep: a Friend slot still showing a member pm no longer
// lists (kicked/left while the roster key didn't change, or the cozmo member
// store lagged the removal) gets cleared immediately instead of waiting for
// a full re-drive. pm's GetPartyMemberNames is the membership authority -
// the store is only an attribute source.
static void ReconcileRemoteSlots(UObject* PartySystem,
	const std::wstring liveIds[3], int liveCount)
{
	if (!PartySystem) return;
	auto* sysBase = reinterpret_cast<uint8_t*>(PartySystem);
	for (int i = 1; i <= 3; ++i)
	{
		UObject* slot = *reinterpret_cast<UObject**>(
			sysBase + 0x4C0 + (i - 1) * 8);
		if (!slot) continue;
		auto* sb = reinterpret_cast<uint8_t*>(slot);
		auto* fs = reinterpret_cast<FString*>(sb + 0x4E0);
		if (!fs->Data() || fs->Count() <= 1) continue;
		const std::wstring shown(fs->Data(), fs->Count() - 1);
		bool live = false;
		for (int j = 0; j < liveCount; ++j)
			if (liveIds[j] == shown) { live = true; break; }
		if (!live)
		{
			std::string narrow;
			for (wchar_t c : shown) narrow += (c < 128) ? (char)c : '?';
			Say("party-drive: clearing ghost slot id='" + narrow + "'");
			ClearRemoteSlotWidget(slot);
		}
	}
}

// Member id currently shown on each Friend slot (ShowPartyMember already ran)
// - skipping a repeat spawn on attr-only re-drives avoids duplicate actors.
static std::wstring s_ShownMemberIds[3];

// Reads an engine FString {wchar_t* Data; int32 Num; int32 Max} for logging.
static std::string ReadEngineFString(uint8_t* base, size_t off)
{
	auto* fs = reinterpret_cast<FString*>(base + off);
	if (!fs->Data() || fs->Count() <= 0) return "";
	const wchar_t* w = fs->Data();
	std::string out;
	for (int i = 0; i < fs->Count() - 1 && i < 64; ++i)
		out += (w[i] >= 32 && w[i] < 127) ? static_cast<char>(w[i]) : '?';
	return out;
}

// Logs a UFunction's real param layout from the Children UProperty chain
// (name, class, offset, size) plus ParmsSize - these widgets are pure-BP so
// the SDK has no param structs for them.
static void DumpFunctionParms(UFunction* fn)
{
	if (!fn) return;
	std::string s = "parms '" + fn->GetName() + "' num=" +
		std::to_string(static_cast<int>(fn->NumParms)) +
		" size=" + std::to_string(fn->ParmsSize) + ":";
	for (UField* f = fn->Children; f; f = f->Next)
	{
		auto* b = reinterpret_cast<uint8_t*>(f);
		s += " [" + f->GetName() + ":" + f->Class->GetName() +
			" @0x" + ([&]{ char t[8]; snprintf(t, 8, "%X", *reinterpret_cast<int32_t*>(b + 0x44)); return std::string(t); })() +
			" sz=" + std::to_string(*reinterpret_cast<int32_t*>(b + 0x34)) + "]";
	}
	Say(s);
}

// Dumps every UFunction on a widget class (and supers) - used once to find
// the native badge/name entry points on the pure-BP party slot classes.
static void DumpClassFunctionNames(UObject* obj, const char* tag)
{
	if (!obj) return;
	for (UClass* c = obj->Class; c; c = static_cast<UClass*>(c->SuperField))
	{
		std::string s = std::string(tag) + " class '" + c->GetName() + "' fns:";
		int n = 0;
		for (UField* f = c->Children; f; f = f->Next)
		{
			if (n++ >= 60) { s += " ..."; break; }
			s += " " + f->GetName();
		}
		Say(s);
	}
}

static void SetWidgetTextBlock(UObject* textBlock, const std::wstring& text);   // defined below
// The local party slot's name (the one over your own lobby character, with the crown and
// mic). InitializeLocalUI fills it from the local platform identity, whose nickname is the
// PC name here ("DESKTOP-PC") - not the player's account. Overwrite it with the account
// name (-RVGuestName = the launcher username). Re-applied every couple of seconds in the
// lobby since the slot's own refreshes can put the platform name back.
static void ApplyLocalSlotAccountName(UObject* partySystem)
{
	if (!partySystem) return;
	UObject* localSlot = *reinterpret_cast<UObject**>(reinterpret_cast<uint8_t*>(partySystem) + 0x4D8);
	if (!localSlot) return;
	if (UObject* nt = FindChildWidgetByName(static_cast<UWidget*>(localSlot), "NameText"))
		SetWidgetTextBlock(nt, ResolvedGuestName());
}

// Local slot identity + badge: PlayerId/PartyMemberInfo fields, isLocal flag,
// then the slot's own zero-param handlers (InitializeLocalUI resolves the
// name/platform/mic row, ShowPlayerInfo raises the badge). Runs in party AND
// solo - retail shows the local badge + leader crown over your own head in
// an empty lobby too. Returns the local slot when we lead (for LeaderSlot).
static UObject* PopulateLocalSlot(uint8_t* sysBase,
	const CozmoMemberView* views, int memberTotal,
	const std::wstring& localId, const std::wstring& leaderId)
{
	UObject* localSlot = *reinterpret_cast<UObject**>(sysBase + 0x4D8);
	if (!localSlot || localId.empty()) return nullptr;
	const FPartyMemberInfo* localInfo =
		FindMemberView(views, memberTotal, localId);
	const bool isLeader = leaderId.empty() || localId == leaderId;
	WritePartySlotMember(localSlot, localId, localInfo, isLeader);
	reinterpret_cast<uint8_t*>(localSlot)[0x4D9] = 1; // isLocalPlayer
	CallZeroParam(localSlot, "InitializeLocalUI");
	CallZeroParam(localSlot, "UpdateLocalPlayerAttribute");
	CallZeroParam(localSlot, "UpdatePlayerInfoData");
	CallZeroParam(localSlot, "SetIsInParty");
	CallZeroParam(localSlot, "SetPartyLeader");
	CallZeroParam(localSlot, "ShowPlayerInfo");
	ApplyLocalSlotAccountName(reinterpret_cast<UObject*>(sysBase));
	return isLeader ? localSlot : nullptr;
}

// Drive the party-system widget's own populate path. Verified model (SURVEY):
// every relevant BP handler is ZERO-param and reads widget FIELDS - so we
// write the state first (MemberArray@0x568 roster, per-slot PlayerId@0x4E0 /
// PartyMemberInfo@0x570 incl. attributes, LeaderSlot@0x550), then fire the
// native handlers so their BP runs against real data. Remote actor clothing
// goes through the customizer directly (member's own Loadout_* attributes ->
// GetLoadoutFromAttributes -> SetBaseLoadout) instead of hoping BP reads it.
// Runs once per (widget instance + roster).
static void DriveNativePartyWidget(UObject* PartySystem,
	const std::wstring* memberIds, int memberCount)
{
	static UFunction* fnInitializeSlotsWithCustomizers = nullptr;
	static UClass* s_ResolvedCls = nullptr;
	if (s_ResolvedCls != PartySystem->Class)
	{
		s_ResolvedCls = PartySystem->Class;
		fnInitializeSlotsWithCustomizers = FindClassFunction(PartySystem, "InitializeSlotsWithCustomizers");
		Say("party-drive resolved: InitializeSlotsWithCustomizers=" +
			std::to_string(fnInitializeSlotsWithCustomizers != nullptr));
		auto* dBase = reinterpret_cast<uint8_t*>(PartySystem);
		DumpClassFunctionNames(
			*reinterpret_cast<UObject**>(dBase + 0x4C0), "slot-dump");
		DumpClassFunctionNames(
			*reinterpret_cast<UObject**>(dBase + 0x4D8), "local-slot-dump");
	}

	auto* sysBase = reinterpret_cast<uint8_t*>(PartySystem);
	USheikPartyManager* pm = FindLiveObject<USheikPartyManager>();
	const std::wstring localId = LocalCozmoId();
	const std::wstring leaderId = CozmoPartyLeaderId();

	// Full member records (local + remote) from the cozmo.dll attribute store.
	CozmoMemberView views[4]; void* buf = nullptr;
	const int memberTotal = FetchCozmoPartyMembers(views, &buf);

	// Wires CharacterCustomizer on each WBP_Sheik_PartySlot_C from the menu's
	// PartyCustomizers array - must exist before slots/dressing read it.
	if (fnInitializeSlotsWithCustomizers)
		PartySystem->ProcessEvent(fnInitializeSlotsWithCustomizers, nullptr);

	// Reset the remote slots + roster first: handles member departure and
	// reorder without leaving ghost actors on the chairs.
	ClearRemoteSlotWidgets(PartySystem);

	// Membership authority is pm's roster (memberIds) - the cozmo member
	// store can lag a removal (player_left clears membership before the
	// IGCozmoClientParty list shrinks), which is what left kicked players
	// rendered on the leader's lobby. Render pm's list; the store only
	// supplies attributes. A pm member missing from the store still renders
	// (name-only until member_data lands).
	CozmoMemberView live[4]; int liveTotal = 0;
	if (const FPartyMemberInfo* li =
			FindMemberView(views, memberTotal, localId))
	{
		live[liveTotal].id = localId; live[liveTotal].info = li; ++liveTotal;
	}
	for (int i = 0; i < memberCount && liveTotal < 4; ++i)
	{
		if (memberIds[i] == localId) continue;
		live[liveTotal].id = memberIds[i];
		live[liveTotal].info = FindMemberView(views, memberTotal, memberIds[i]);
		++liveTotal;
	}

	// Roster the widget's zero-param handlers iterate.
	if (liveTotal > 0) WritePartySystemMemberArray(sysBase, live, liveTotal);

	// Local slot: identity fields the badge resolves name/platform/mic from.
	UObject* leaderSlot =
		PopulateLocalSlot(sysBase, live, liveTotal, localId, leaderId);

	// Remote slots: fields first, then zero-param handlers, then dress the
	// actor with THIS member's own attributes.
	int slotIndex = 1;
	for (int i = 0; i < memberCount && slotIndex <= 3; ++i)
	{
		if (memberIds[i] == localId) continue;
		const FPartyMemberInfo* info =
			FindMemberView(views, memberTotal, memberIds[i]);
		UObject* slot = *reinterpret_cast<UObject**>(
			sysBase + 0x4C0 + (slotIndex - 1) * 8);
		if (!slot)
		{
			Say("party-drive: no Friend" + std::to_string(slotIndex) +
				" slot widget - skipping member");
			++slotIndex;
			continue;
		}
		const bool isLeader = (memberIds[i] == leaderId);
		WritePartySlotMember(slot, memberIds[i], info, isLeader);
		CallZeroParam(slot, "SetIsInParty");
		CallZeroParam(slot, "SetPartyLeader");
		CallZeroParam(slot, "UpdatePlayerInfoData");
		CallZeroParam(slot, "ShowPlayerInfo");
		DressRemoteActor(slot, info, pm);
		if (isLeader) leaderSlot = slot;
		Say("party-drive: slot" + std::to_string(slotIndex) +
			" populated id='" + ReadEngineFString(
				reinterpret_cast<uint8_t*>(slot), 0x4E0) +
			"' info='" + ReadEngineFString(
				reinterpret_cast<uint8_t*>(slot), 0x570) +
			"' leader=" + std::to_string(isLeader));
		++slotIndex;
	}
	*reinterpret_cast<UObject**>(sysBase + 0x550) = leaderSlot;

	// Now that all fields/MemberArray are populated, run the widget's own
	// zero-param populate handlers so its BP refreshes badges/overlays.
	CallZeroParam(PartySystem, "UpdateIsInParty");
	CallZeroParam(PartySystem, "OnPartyCreated");
	CallZeroParam(PartySystem, "OnPartyPlayerJoined");
	CallZeroParam(PartySystem, "OnPartyMemberDataUpdated");
	CallZeroParam(PartySystem, "UpdatePlayerSlotWithAttributes");
	CallZeroParam(PartySystem, "RefreshPartyMemberInfo");
	CallZeroParam(PartySystem, "ShowPartyMember");

	if (buf) EngineFree(buf);
	(void)memberIds; (void)memberCount; // roster comes from the member store
}

// --- Badge/name overlay fix (ported from FrontendPanelsUI::SetPartySlotNameImpl)
// A party slot holds three mutually-exclusive overlays (PlayerInfoOverlay /
// FriendInviteOverlay / SocialMenuOverlay) and the Friend slots park on the
// "+" invite box; inside WBP_Sheik_PlayerInfo the inner InfoOverlay stays
// collapsed and DataPreloader_Image (the spinner over the member's head) stays
// visible until the name resolves. The widget re-asserts the "+" state on its
// own tick, so these swaps must be re-applied continuously, not once.

static void SetWidgetVisibility(UObject* w, uint8_t vis)
{
	if (!w) return;
	static UFunction* s_Fn = UObject::FindObject<UFunction>(
		"Function UMG.Widget.SetVisibility");
	if (!s_Fn) return;
	struct { uint8_t InVisibility; } p{ vis };
	GuardedProcessEvent(w, s_Fn, &p);
}

static void SetNamedWidgetVisibility(UObject* root, const char* name, uint8_t vis)
{
	if (UObject* w = FindChildWidgetByName(static_cast<UWidget*>(root), name))
		SetWidgetVisibility(w, vis);
}

static void SetWidgetTextBlock(UObject* textBlock, const std::wstring& text)
{
	if (!textBlock) return;
	static UKismetTextLibrary* s_KTL = UObject::FindObject<UKismetTextLibrary>();
	static UFunction* s_SetText = UObject::FindObject<UFunction>(
		"Function UMG.TextBlock.SetText");
	if (!s_KTL || !s_SetText) return;
	struct { FText InText; } p;
	p.InText = s_KTL->Conv_StringToText(FString(text.c_str()));
	GuardedProcessEvent(textBlock, s_SetText, &p);
}

// Applies the full badge state to one WBP_Sheik_PartySlot_* widget:
// name text, PlayerInfoOverlay up, "+" invite overlays down, inner InfoOverlay
// up / DataPreloader_Image down, platform icon switcher -> Windows.
static void ApplyPartySlotBadge(UObject* slot, const std::wstring& name)
{
	if (!slot) return;
	if (UObject* nt = FindChildWidgetByName(static_cast<UWidget*>(slot), "NameText"))
		SetWidgetTextBlock(nt, name);

	SetWidgetVisibility(slot, 0);  // ESlateVisibility::Visible
	SetNamedWidgetVisibility(slot, "PlayerInfoOverlay", 0);
	SetNamedWidgetVisibility(slot, "FriendInviteOverlay", 1);
	SetNamedWidgetVisibility(slot, "SocialMenuOverlay", 1);
	SetNamedWidgetVisibility(slot, "WBP_Sheik_FriendInvite", 1);
	SetNamedWidgetVisibility(slot, "WBP_Sheik_PlayerInfo", 0);

	if (UObject* pinfo = FindChildWidgetByName(static_cast<UWidget*>(slot),
			"WBP_Sheik_PlayerInfo"))
	{
		SetNamedWidgetVisibility(pinfo, "InfoOverlay", 0);
		SetNamedWidgetVisibility(pinfo, "DataPreloader_Image", 1);
		if (UObject* sw = FindChildWidgetByName(static_cast<UWidget*>(pinfo),
				"PlatformIcons_WidgetSwitcher"))
		{
			static UFunction* s_SwitchIdx = UObject::FindObject<UFunction>(
				"Function UMG.WidgetSwitcher.SetActiveWidgetIndex");
			if (s_SwitchIdx)
			{
				struct { int32_t Index; } p{ 0 };
				GuardedProcessEvent(sw, s_SwitchIdx, &p);
			}
		}
	}
}

// Remote lobby character. Two native pieces never run in our flow:
//   1. USheikMainMenu::SetupPartyActors - spawns one MenuActor +
//      SheikUIActorCustomizer per PartyCharacterTransforms pad into
//      PartyCustomizers. ProcessEvent-only entry (widget BP binding that never
//      fires); self-guarded to no-op once counts match, but it appends a FULL
//      set whenever counts differ, so it must only run while the array is
//      completely empty.
//   2. The party-system widget's own populate path (DriveNativePartyWidget)
//      which wires those customizers into the FriendN slots and calls
//      ShowPartyMember on each.
// --- PARTYSURVEY: fresh ground truth ----------------------------------------
// The handoff docs predate several manual experiments; this re-verifies every
// offset and BP function signature the party drive relies on, live. Structural
// dump runs once when WBP_Sheik_PartySystem is found; the member dump runs
// once the cozmo member store has entries (needs a real party).
static void PartySurveyStructure(UObject* partySystem, USheikMainMenu* menu)
{
	static bool s_Done = false;
	if (s_Done || !partySystem) return;
	s_Done = true;
	auto* sb = reinterpret_cast<uint8_t*>(partySystem);
	auto ptrStr = [](void* p) { char b[24]; sprintf_s(b, "%p", p); return std::string(b); };
	Say("SURVEY sys fields: Friend1@4C0=" + ptrStr(*(void**)(sb + 0x4C0)) +
		" Friend2=" + ptrStr(*(void**)(sb + 0x4C8)) +
		" Friend3=" + ptrStr(*(void**)(sb + 0x4D0)) +
		" LocalPlayer@4D8=" + ptrStr(*(void**)(sb + 0x4D8)) +
		" SlotArray@4E8 n=" + std::to_string(reinterpret_cast<TArray<UObject*>*>(sb + 0x4E8)->Count()) +
		" NumMembers@4F8=" + std::to_string(*reinterpret_cast<int32_t*>(sb + 0x4F8)) +
		" InParty@510=" + std::to_string(sb[0x510]) +
		" LeaderSlot@550=" + ptrStr(*(void**)(sb + 0x550)) +
		" MemberArray@568 n=" + std::to_string(reinterpret_cast<TArray<uint8_t*>*>(sb + 0x568)->Count()));
	DumpClassFunctionNames(partySystem, "sys-dump");
	static const char* kSysFns[] = {
		"UpdateIsInParty", "OnPartyCreated", "OnPartyJoined", "OnPartyLeft",
		"OnPartyPlayerJoined", "OnPartyPlayerLeft", "OnPartyMemberDataUpdated",
		"OnPartyMemberAttributesUpdated", "UpdatePlayerSlotWithAttributes",
		"ShowPartyMember", "HidePartyMember", "RefreshPartyMemberInfo",
		"GetPartyLeader", "HasPartyMembers", "GetPartySlotForPlayerId",
		"HideAllPartyPlayerInfos", "CloseAllContextualMenus",
		"ResetPartySlotWidgets", "DemoteCurrentPartyLeader",
		"InitializeSlotsWithCustomizers", "OnPartyPlayerKicked",
		"OnPartyDisbanded", "OnPartyLeaderChanged",
	};
	for (const char* n : kSysFns)
	{
		UFunction* f = FindClassFunction(partySystem, n);
		Say(std::string("SURVEY sysfn ") + n + "=" + (f ? "Y" : "-"));
		if (f) DumpFunctionParms(f);
	}
	// Per-slot field readback + slot-class signatures.
	static const char* kSlotFns[] = {
		"GetPlayerId", "SetData", "GetData", "UpdatePlayerInfoData",
		"SetIsInParty", "SetPartyLeader", "ClearPlayerId", "HidePlayerInfo",
		"ShowPlayerInfo", "ShowFriendInvitePrompt", "HideFriendInvitePrompt",
		"InitializeLocalUI", "UpdateLocalPlayerAttribute", "SetIsOnLandingPage",
		"HasPartyMembers", "SetShowsIncomingInvite", "OnPartyMemberPromoted",
		"UpdateMuteButton", "UpdateVoiceChatTalking", "OpenContextualMenu",
		"HideContextualMenu", "SetData",
	};
	for (int i = 0; i < 4; ++i)
	{
		UObject* slot = *reinterpret_cast<UObject**>(sb + 0x4C0 + i * 8);
		if (!slot) { Say("SURVEY slot" + std::to_string(i) + " null"); continue; }
		auto* b = reinterpret_cast<uint8_t*>(slot);
		Say("SURVEY slot" + std::to_string(i) + " '" + slot->GetName() +
			"' PlayerId@4E0='" + ReadEngineFString(b, 0x4E0) +
			"' isLocal@4D9=" + std::to_string(b[0x4D9]) +
			" leader@4DA=" + std::to_string(b[0x4DA]) +
			" ctxMenu@4C0=" + ptrStr(*(void**)(b + 0x4C0)) +
			" playerInfo@4D0=" + ptrStr(*(void**)(b + 0x4D0)) +
			" customizer@550=" + ptrStr(*(void**)(b + 0x550)) +
			" xplay@568=" + std::to_string(b[0x568]) +
			" info.PlayerId@570='" + ReadEngineFString(b, 0x570) +
			"' plat@900=" + std::to_string(b[0x900]) +
			" ProductId@908='" + ReadEngineFString(b, 0x908) + "'");
		if (i == 3) DumpClassFunctionNames(slot, "localslot-dump");
		if (i == 0)
			for (const char* n : kSlotFns)
			{
				UFunction* f = FindClassFunction(slot, n);
				Say(std::string("SURVEY slotfn ") + n + "=" + (f ? "Y" : "-"));
				if (f) DumpFunctionParms(f);
			}
		// The slot's own contextual menu widget - needed for the
		// Promote/Kick/Leave/Report/Block work.
		if (UObject* ctx = *reinterpret_cast<UObject**>(b + 0x4C0))
		{
			DumpClassFunctionNames(ctx, "ctxmenu-dump");
			Say("SURVEY slot" + std::to_string(i) + " ctxMenu IsOpen@509=" +
				std::to_string(reinterpret_cast<uint8_t*>(ctx)[0x509]));
		}
	}
	// Menu pad customizers -> which pad/slot each belongs to.
	if (menu)
	{
		const auto& custs = menu->PartyCustomizers;
		Say("SURVEY menu PartyCustomizers=" + std::to_string(custs.Count()) +
			" transforms=" + std::to_string(menu->PartyCharacterTransforms.Count()));
		for (int32_t i = 0; i < custs.Count(); ++i)
		{
			auto* c = reinterpret_cast<uint8_t*>(custs[i]);
			if (!c) continue;
			Say("SURVEY customizer[" + std::to_string(i) + "] PartySlot@58=" +
				std::to_string(*reinterpret_cast<int32_t*>(c + 0x58)) +
				" Actor@48=" + ptrStr(*(void**)(c + 0x48)));
		}
	}
}

// Dumps what cozmo.dll actually stored per member (player_joined /
// member_data_updated) - verifies Loadout_* presence + key encoding.
static void PartySurveyMembers()
{
	static bool s_Done = false;
	if (s_Done) return;
	CozmoMemberView views[4]; void* buf = nullptr;
	const int n = FetchCozmoPartyMembers(views, &buf);
	if (n == 0) return;
	s_Done = true;
	Say("SURVEY cozmo members=" + std::to_string(n));
	for (int i = 0; i < n; ++i)
	{
		const FPartyMemberInfo* m = views[i].info;
		std::string line = "SURVEY member '" +
			std::string(views[i].id.begin(), views[i].id.end()) + "'";
		if (m)
		{
			line += " meta='" + ReadEngineFString(
				reinterpret_cast<uint8_t*>(const_cast<FPartyMemberInfo*>(m)), 0x10) +
				"' attrs=" + std::to_string(m->Attributes.Count()) + " [";
			for (int32_t a = 0; a < m->Attributes.Count() && a < 24; ++a)
			{
				const FMatchmakerPlayerAttribute& e = m->Attributes[a];
				auto narrow = [](const FString& s, int cap) {
					std::string o;
					if (s.Data()) for (int32_t c = 0; c < s.Count() - 1 && c < cap; ++c)
						o += (s.Data()[c] >= 32 && s.Data()[c] < 127)
							? (char)s.Data()[c] : '?';
					return o;
				};
				line += " " + narrow(e.AttributeName, 32) + "=" +
					narrow(e.ValueAttributeString, 24) + "(" +
					narrow(e.AttributeType, 16) + ")";
			}
			line += " ]";
		}
		Say(line);
	}
	// Local player's own published attribute set - the Loadout_* encoding the
	// remote side expects.
	if (USheikPartyManager* pm = FindLiveObject<USheikPartyManager>())
	{
		static UFunction* fnLocal = UObject::FindObject<UFunction>(
			"Function Sheik.SheikPartyManager.GetLocalPlayerAttributeData");
		if (fnLocal)
		{
			struct { FPlayerPartyAttributesInfo rv; } p{};
			if (GuardedProcessEvent(pm, fnLocal, &p))
			{
				auto nameOf = [](const FName& nm) { return nm.GetName(); };
				Say("SURVEY local attrs: name='" +
					ReadEngineFString(reinterpret_cast<uint8_t*>(&p.rv), 0) +
					"' clout=" + std::to_string(p.rv.CloutLevel) +
					" body=" + nameOf(p.rv.Loadout.BodyShapeId) +
					" head=" + nameOf(p.rv.Loadout.HeadShapeId) +
					" skin=" + nameOf(p.rv.Loadout.SkinColorId) +
					" eye=" + nameOf(p.rv.Loadout.EyeColorId) +
					" brow=" + nameOf(p.rv.Loadout.EyebrowId) +
					" accessories=" + std::to_string(p.rv.Loadout.Accessories.Count()));
			}
		}
	}
	if (buf) EngineFree(buf);
}

// Set by the match-return scheduler (MaybeRedriveLobbyActors); consumed here
// to reset all drive state so the reloaded frontend map gets the full
// SetupPartyActors + widget populate pass again.
static bool s_ForcePartyRedrive = false;

// Deferred incoming-invite prompt: armed by Hook_HandleQPAIC on a genuine
// reason=1 invite. The native pm+0x2c8 broadcast reaches PartySystem listeners
// only when the party bar's invite binding is live; in-party states route the
// display to the social roster badge instead, leaving the player with no
// visible prompt. Fire the same zero-param BP handlers the native chain uses:
// the FriendInvite widget inside each slot reads the pending-invite list from
// the party manager itself, so no data marshalling is needed.
static void DriveIncomingInvitePrompt(USheikMainMenu* menu)
{
	USheikPartyManager* pm = FindLiveObject<USheikPartyManager>();
	if (!pm) return;
	struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
	auto* inv = reinterpret_cast<FSL*>(reinterpret_cast<uint8_t*>(pm) + 0x978);
	if (!inv->Data || inv->Count <= 1) return;  // already consumed/revoked
	UObject* ps = menu ? FindPartySystemWidget(menu) : nullptr;
	if (!ps) return;
	auto* sysBase = reinterpret_cast<uint8_t*>(ps);
	int shown = 0;
	for (int i = 0; i < 3; ++i)
	{
		UObject* slot = *reinterpret_cast<UObject**>(sysBase + 0x4C0 + i * 8);
		if (!slot) continue;
		auto* sb = reinterpret_cast<uint8_t*>(slot);
		auto* pid = reinterpret_cast<FSL*>(sb + 0x4E0);
		if (pid->Data && pid->Count > 1) continue;  // occupied member slot
		CallZeroParam(slot, "SetShowsIncomingInvite");
		CallZeroParam(slot, "ShowFriendInvitePrompt");
		++shown;
	}
	// Party-system-level handlers (param-verified zero before calling).
	static const char* sysFns[] = {
		"ShowAndResetFriendInvite", "FocusOnlyOnPartyInvitation",
		"SetPartySlotToShowIncomingInvite" };
	for (const char* n : sysFns)
		if (UFunction* fn = FindClassFunction(ps, n))
		{
			if (fn->NumParms == 0) GuardedProcessEvent(ps, fn, nullptr);
			else Say("invite-prompt: sys fn '" + std::string(n) +
				"' takes " + std::to_string((int)fn->NumParms) + " parms - skipped");
		}
	Say("invite-prompt: drove incoming-invite prompt on " +
		std::to_string(shown) + " slot(s)");
}

static void TickPartyLobbyActorsInner()
{
	static const USheikMainMenu* s_Menu = nullptr;
	static int s_Attempts = 0;
	static UObject* s_DrivenSys = nullptr;
	static std::wstring s_DrivenKey;
	static UObject* s_SoloDriven = nullptr;
	static ULONGLONG s_DiagNext = 0;
	const ULONGLONG now = GetTickCount64();

	// Match-return redrive: the frontend map was reloaded, so every cached
	// pointer below (menu, widget, solo flag) refers to the OLD map's objects
	// and s_Attempts may be latched at -1 from a prior menu. Clear all of it
	// so the new menu runs the full SetupPartyActors + widget populate again.
	if (s_ForcePartyRedrive)
	{
		s_ForcePartyRedrive = false;
		s_Menu = nullptr;
		s_Attempts = 0;
		s_DrivenSys = nullptr;
		s_DrivenKey.clear();
		s_SoloDriven = nullptr;
		Say("party-drive: match-return redrive - state reset");
	}

	auto* menu = FindVisibleMainMenu();
	// Deferred incoming-invite prompt armed by Hook_HandleQPAIC - fires ~700ms
	// after the invite resolves so the native broadcast path gets first shot.
	if (s_InvitePromptAt && now >= s_InvitePromptAt)
	{
		s_InvitePromptAt = 0;
		DriveIncomingInvitePrompt(menu);
	}
	// Fresh verification: dump widget structure/fields once the party-system
	// widget exists (even solo), and the cozmo member store once a real
	// remote member is present. Replaces stale handoff-doc offsets.
	if (menu)
	{
		if (UObject* ps = FindPartySystemWidget(menu))
		{
			PartySurveyStructure(ps, menu);
			if (CozmoPartyMemberCount() >= 2) PartySurveyMembers();
			static ULONGLONG s_NameNext = 0;
			if (now >= s_NameNext) { s_NameNext = now + 2000; ApplyLocalSlotAccountName(ps); }
		}
	}

	// Nothing to do unless the party actually has a remote member - but if a
	// member just left, hide their slot/actor first or the ghost character
	// stays sitting on the beach chair until the party is cancelled. Retail
	// still shows the LOCAL badge + crown solo, so populate the local slot
	// once per widget instance here too.
	if (CozmoPartyMemberCount() < 2)
	{
		UObject* ps = s_DrivenSys;
		if (!ps && menu) ps = FindPartySystemWidget(menu);
		if (ps)
		{
			if (s_DrivenSys)
			{
				Say("party-drive: party dropped to solo - clearing remote slots");
				ClearRemoteSlotWidgets(s_DrivenSys);
				// Kicked / left: re-seat a party of our own and update the Play button right away.
				g_PartyFastUntil = GetTickCount64() + 15000;
			}
			if (ps != s_SoloDriven)
			{
				s_SoloDriven = ps;
				auto* sysBase = reinterpret_cast<uint8_t*>(ps);
				CozmoMemberView views[4]; void* buf = nullptr;
				const int total = FetchCozmoPartyMembers(views, &buf);
				const std::wstring localId = LocalCozmoId();
				const std::wstring leaderId = CozmoPartyLeaderId();
				if (total > 0)
					WritePartySystemMemberArray(sysBase, views, total);
				if (UObject* ls = PopulateLocalSlot(
						sysBase, views, total, localId, leaderId))
					*reinterpret_cast<UObject**>(sysBase + 0x550) = ls;
				CallZeroParam(ps, "UpdateIsInParty");
				CallZeroParam(ps, "RefreshPartyMemberInfo");
				Say("party-drive: solo local slot populated");
				if (buf) EngineFree(buf);
			}
		}
		s_Menu = nullptr;
		s_Attempts = 0;
		s_DrivenSys = nullptr;
		s_DrivenKey.clear();
		return;
	}
	s_SoloDriven = nullptr; // in a party again - re-arm solo drive for later

	if (!menu)
	{
		if (now >= s_DiagNext) { s_DiagNext = now + 10000; Say("party-actors: no visible USheikMainMenu"); }
		return;
	}
	if (menu != s_Menu)
	{
		s_Menu = menu;
		s_Attempts = 0;              // fresh menu instance -> fresh customizer array
		s_DrivenSys = nullptr;       // widget tree belongs to the old menu
		s_DrivenKey.clear();
	}

	// SetupPartyActors bails ("Cannot initialize party actors without valid
	// accessory system") when +0x480 is null; borrow a live system the same
	// way the full client's EnsureAccessorySystem does.
	if (!menu->SheikAccessorySystem)
	{
		USheikAccessorySystem* sys = nullptr;
		for (USheikLockerRoom* lr : UObject::FindObjects<USheikLockerRoom>())
			if (lr && lr->AccessorySystem) { sys = lr->AccessorySystem; break; }
		if (!sys)
			for (USheikAccessorySystem* cand : UObject::FindObjects<USheikAccessorySystem>())
				if (cand && cand->GetName().find("Default__") == std::string::npos)
				{ sys = cand; break; }
		if (!sys)
		{
			if (now >= s_DiagNext) { s_DiagNext = now + 10000; Say("party-actors: no live accessory system yet"); }
			return;
		}
		menu->SetSheikAccessorySystem(sys);
		Say("party-actors: added accessory system into USheikMainMenu");
	}

	const int32_t transforms = menu->PartyCharacterTransforms.Count();
	const int32_t customizers = menu->PartyCustomizers.Count();
	if (transforms <= 0)
	{
		if (now >= s_DiagNext) { s_DiagNext = now + 10000; Say("party-actors: menu has no party transforms yet"); }
		return;
	}
	if (customizers == 0 && s_Attempts >= 0)
	{
		if (s_Attempts >= 8)
		{
			s_Attempts = -1;
			Say("party-actors: SetupPartyActors produced no customizers after 8 tries");
		}
		else
		{
			static UFunction* s_FnSetup = UObject::FindObject<UFunction>(
				"Function Sheik.SheikMainMenu.SetupPartyActors");
			if (s_FnSetup)
			{
				++s_Attempts;
				if (GuardedProcessEvent(menu, s_FnSetup, nullptr))
					Say("party-actors: invoked SetupPartyActors (transforms=" +
						std::to_string(transforms) + " attempt=" + std::to_string(s_Attempts) + ")");
			}
			else if (now >= s_DiagNext)
			{
				s_DiagNext = now + 10000;
				Say("party-actors: SetupPartyActors UFunction unresolved");
			}
		}
	}
	else if (customizers != 0 && customizers != transforms && s_Attempts == 0)
	{
		s_Attempts = -1;  // logged once
		Say("party-actors: PartyCustomizers partially populated (" +
			std::to_string(customizers) + "/" + std::to_string(transforms) +
			") - skipping SetupPartyActors");
	}

	// Widget drive + badge upkeep need the party-system widget.
	UObject* partySystem = FindPartySystemWidget(menu);
	if (!partySystem)
	{
		if (now >= s_DiagNext) { s_DiagNext = now + 10000; Say("party-actors: WBP_Sheik_PartySystem not found in menu tree"); }
		return;
	}
	USheikPartyManager* pm = FindLiveObject<USheikPartyManager>();
	if (!pm) return;
	std::wstring memberIds[3];
	const int memberCount = CollectRemoteMemberIds(pm, memberIds);
	ReconcileRemoteSlots(partySystem, memberIds, memberCount);

	// Native populate: once per (widget instance + roster) - the calls mutate
	// native slot state, so they are not per-tick idempotent.
	if (memberCount > 0)
	{
		std::wstring key;
		for (int i = 0; i < memberCount; ++i) { key += memberIds[i]; key += L';'; }
		if (s_DrivenSys != partySystem || s_DrivenKey != key)
		{
			s_DrivenSys = partySystem;
			s_DrivenKey = key;
			Say("party-drive: driving WBP_Sheik_PartySystem for " +
				std::to_string(memberCount) + " remote member(s) (customizers=" +
				std::to_string(customizers) + "/" + std::to_string(transforms) + ")");
			DriveNativePartyWidget(partySystem, memberIds, memberCount);
		}
	}
	else if (now >= s_DiagNext)
	{
		s_DiagNext = now + 10000;
		Say("party-actors: in party but no remote member ids");
	}

	// Badge upkeep via manual overlay swaps is DISABLED - user wants the
	// native path (slot's own BP driven by UpdatePlayerSlotWithAttributes /
	// PartyMemberInfo@0x570), not the frontend-imported hack. The dumps above
	// will reveal the correct native call/params; ApplyPartySlotBadge is kept
	// for comparison testing only.
	(void)0;
}

static void TickPartyLobbyActors()
{
	__try { TickPartyLobbyActorsInner(); }
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

// ---------------------------------------------------------------------------
// Native UI/player-data retrieval kick.
//
// The retail login screen drove this chain; with it gone nothing calls it, so
// the frontend sits on spinners: zero /titlestorage requests, zero playerdata
// downloads, OnDataRetrieved never fires. This ports the proven order from the
// full client's TickNativeDownloads (FrontendPanelsUI.cpp):
//
//   1. USheikPlayerDataManager::DownloadPlayerDataDirectlyToTheClient â€” FIRST,
//      because the rep system's post-parse upload fails client-side
//      (Upload_NoPlayerDataLoaded / PD-012 -> logout) without downloaded state.
//   2. Poll HasPlayerDataDownloadedAtLeastOnce; retry the download every 5s.
//   3. ClientLoadRepData (exe+0x13C22F0) on USheikRepSystem â€” creates
//      SheikRepTitleStorageInterface and starts repdata/repgrouping download.
//      UIClientGameInstance (+0x170) must be set first.
//   4. Prime progressiondata.json via IGCozmoCommonTitleStorage::
//      DownloadFileToMemory (the exec reads the cache; it does not fetch).
//   5. ExecDownloadProgressionDataTitleStorage +
//      ExecTitleCard_DownloadTitleCardLoadout on the game instance, plus the
//      native LoadProgressionData (season defs + battle-pass tiers).
//   6. USheikUITitleStorageInterface::RequestUIData â€” the 6-file UI manifest
//      (notices, game-mode modules, feature entitlements, RMT categories).
// ---------------------------------------------------------------------------
// Set while Client.dll itself calls a UFunction (lobby downloads, menu fixes): PatchProcessEvent then
// doesn't report Exec* calls made inside it as console commands the player typed.
static thread_local int t_RVOwnCall = 0;
static bool GuardedProcessEvent(UObject* obj, UFunction* fn, void* params)
{
	bool ok = true;
	++t_RVOwnCall;
	__try
	{
		obj->ProcessEvent(fn, params);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
	--t_RVOwnCall;
	return ok;
}

// Dev bisect switch: RVBISECT=name1,name2 in the environment turns those pieces of ours off for one
// run, so the self-test can find which one a crash needs. Unset (every normal launch) it does nothing.
static bool BisectOff(const char* name)
{
	static const std::string s_list = [] {
		char buf[512] = {};
		const DWORD n = GetEnvironmentVariableA("RVBISECT", buf, sizeof(buf));
		return (n > 0 && n < sizeof(buf)) ? "," + std::string(buf, n) + "," : std::string();
	}();
	return !s_list.empty() && s_list.find("," + std::string(name) + ",") != std::string::npos;
}

// A dev switch that ships inert: true only when a file with this name sits next to the game exe,
// so a normal install is unaffected. Used where an experiment should not be compiled out but must
// not run unless asked for (e.g. reading a matchmaking request without travelling).
static bool DevFlagPresent(const wchar_t* name)
{
	wchar_t path[MAX_PATH] = {};
	if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return false;
	std::wstring p(path);
	const size_t slash = p.find_last_of(L"\\/");
	if (slash == std::wstring::npos) return false;
	p.resize(slash + 1);
	p += name;
	return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// FindObject<T> returns the CDO first (NULL fields); take the first live one.
// Remembered per type: every call used to walk the whole object list (2M+ entries in a match) - many
// periodic jobs call this every 0.5-2 s, which players felt as stutter. The remembered object is checked
// cheaply (still in its object-list slot, not unreachable) on every call; a type that isn't there is
// searched for again at most once a second. Actors (game state, controller) are per map - not remembered.
static bool IsLiveUObjectPtr(const void* p);   // defined below
template <typename T>
static T* FindLiveObjectScan()
{
	for (T* obj : UObject::FindObjects<T>())
		if (obj && obj->GetName().find("Default__") == std::string::npos)
			return obj;
	return nullptr;
}
template <typename T>
static T* FindLiveObject()
{
	if constexpr (std::is_base_of_v<AActor, T>) return FindLiveObjectScan<T>();
	else
	{
		static T* s_Obj = nullptr;
		static ULONGLONG s_NextScan = 0;
		if (s_Obj && IsLiveUObjectPtr(s_Obj)) return s_Obj;
		s_Obj = nullptr;
		const ULONGLONG now = GetTickCount64();
		if (now < s_NextScan) return nullptr;
		s_NextScan = now + 1000;
		s_Obj = FindLiveObjectScan<T>();
		return s_Obj;
	}
}

// ClientLoadRepData (FUN_1413c22f0, RVA 0x13C22F0) takes the RepSystem
// directly. Its frontend gate returns false (no world), so it proceeds to
// create the title-storage interface and kick the download. SEH leaf: no C++
// objects allowed alongside __try (C2712).
typedef unsigned long long (*FnClientLoadRepData)(void*, void*);
static int TryCallClientLoadRepData(void* repSystem, void* gameInstance, void* params)
{
	__try
	{
		// LoadReps sets RepSystem->UIClientGameInstance as its first action;
		// ClientLoadRepData does not, and the completion callback needs it.
		*reinterpret_cast<void**>(static_cast<char*>(repSystem) + 0x170) = gameInstance;
		auto fn = reinterpret_cast<FnClientLoadRepData>(
			reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + 0x13C22F0);
		return fn(repSystem, params) ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// USheikProgressionSystem::LoadProgressionData (FUN_1413d5fe0, RVA 0x13D5FE0)
// - the progression system's own EnumerateFiles -> read progressiondata.json
// + endofmatchbonusdata.json -> parse -> season defs + battle-pass tiers
// chain. The retail frontend-data routine (FUN_1413d6380) runs it right after
// RequestUIData; only the quit-match loading screen reaches that routine, so
// on first load season defs stayed empty ("Unable to find Season Definition
// for desired enum [0]") and the Battle Pass / clout never populated until a
// match quit. ExecDownloadProgressionDataTitleStorage only re-parses the cache
// and never enumerates. Self-guards on a pending request (+0x310).
// Returns 1 started, 0 refused, -1 signature mismatch, -99 fault.
static int LoadProgressionDataLeaf(void* progSys)
{
	__try
	{
		if (!progSys) return 0;
		auto* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
		static const uint8_t sig[] = { 0x40,0x55,0x53,0x56,0x57,0x41,0x55,0x41,0x56,
									   0x48,0x8D,0x6C,0x24,0xD1,0x48,0x81,0xEC,0xB8 };
		if (memcmp(exe + 0x13D5FE0, sig, sizeof(sig))) return -1;
		uint8_t err[0x20] = {}; // FSheikError out (0xC) + slack
		return reinterpret_cast<char(__fastcall*)(void*, void*)>(
			exe + 0x13D5FE0)(progSys, err) ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -99; }
}

// USheikPlayerDataManager "DownloadStatsSingle_Client" (FUN_141352040, RVA
// 0x1352040): binds the completion delegate on StatsDownloadManager (PDM+0x140)
// and runs DownloadSinglePlayer_Client -> BeginDownload -> /stats/get-stats.
// Only the quit-match reload reached it, so the Title Card's Game Records
// spun on first load. Self-guards against a still-bound delegate.
// Returns 1 started, 0 refused, -1 signature mismatch, -99 fault.
static int DownloadStatsSingleClientLeaf(void* pdm)
{
	__try
	{
		if (!pdm) return 0;
		auto* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
		static const uint8_t sig[] = { 0x40,0x53,0x48,0x83,0xEC,0x30,0x48,0x8B,
									   0x81,0x40,0x01,0x00,0x00,0x48,0x8B,0xD9 };
		if (memcmp(exe + 0x1352040, sig, sizeof(sig))) return -1;
		return reinterpret_cast<char(__fastcall*)(void*)>(exe + 0x1352040)(pdm) ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -99; }
}

// THE ONE PENDING REQUEST WE ARE ALLOWED TO ANSWER OURSELVES.
//
// The pending list is a TMap keyed by request TYPE (exe+0x136bf30 is its Remove:
// it hashes the uint8 key and compares it against the first byte of each 0x60-byte
// entry), so entry[0] is the type and there can only ever be ONE legal-document
// request - type 1 - in flight. Remove(1) takes out that one entry and leaves any
// other type alone.
//
// A legal-document request can never complete on the backend: we serve no legal
// documents at all. The game asks for the one for the player's culture, misses,
// logs "Attempt to get Legal Document failed. %s not found. (Saved Culture: %s)
// (Current Culture: %s)" (exe+0x1357860) and raises src=0 sys=4 call=3 err=-1 - and
// goes on doing that for as long as the game is open, with IsDataRetrievalComplete()
// stuck false, which is what leaves the mode screen, the title cards and the battle
// pass empty. So whether that request names a file or not makes no difference to
// us: both are dead, and both are ours to answer. (It used to insist the request
// was empty, which left any client whose lookup produced a file name sitting in a
// blank frontend.)
//
// What we still refuse: anything else in the list. A second live entry is a request
// of some other type, i.e. real in-flight data, and forcing retrieval complete
// underneath it would cut it off.
static bool OnlyLegalDocRequestPending(const uint8_t* pending)
{
	const auto* entries = *reinterpret_cast<uint8_t* const*>(pending);
	const int32_t count = *reinterpret_cast<const int32_t*>(pending + 8);
	const int32_t capacity = *reinterpret_cast<const int32_t*>(pending + 12);
	const int32_t freeCount = *reinterpret_cast<const int32_t*>(pending + 0x34);
	const int32_t bitCount = *reinterpret_cast<const int32_t*>(pending + 0x28);
	if (!entries || count < 1 || count > 64 || capacity < count ||
		freeCount < 0 || count - freeCount != 1 || bitCount < count) return false;
	const auto* bits = *reinterpret_cast<uint32_t* const*>(pending + 0x20);
	if (!bits) bits = reinterpret_cast<const uint32_t*>(pending + 0x10);
	int liveCount = 0;
	bool legalDoc = false;
	for (int32_t i = 0; i < count; ++i)
	{
		if (!(bits[i / 32] & (uint32_t(1) << (i % 32)))) continue;
		++liveCount;
		const uint8_t* entry = entries + i * 0x60;
		const int32_t files = *reinterpret_cast<const int32_t*>(entry + 0x10);
		const int32_t fileCapacity = *reinterpret_cast<const int32_t*>(entry + 0x14);
		const int32_t freeFiles = *reinterpret_cast<const int32_t*>(entry + 0x3c);
		legalDoc = entry[0] == 1 && files >= 0 && files <= fileCapacity && freeFiles >= 0;
	}
	return liveCount == 1 && legalDoc;
}

static int CompleteEmptyLegalDocRequest(USheikUITitleStorageInterface* ui)
{
	__try
	{
		if (!ui) return 0;
		auto* bytes = reinterpret_cast<uint8_t*>(ui);
		if (bytes[0x158] != 1 || bytes[0x159] != 0 ||
			!OnlyLegalDocRequestPending(bytes + 0x98)) return 0;
		auto* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
		static const uint8_t removeSig[] = { 0x40,0x56,0x48,0x83,0xec,0x20,0x8b,0x41,0x08,0x48,0x8b,0xf1,0x44,0x0f,0xb6,0xc2 };
		static const uint8_t getSig[] = { 0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x74,0x24,0x18,0x57,0x48,0x83,0xec,0x40 };
		static const uint8_t releaseSig[] = { 0x40,0x53,0x48,0x83,0xec,0x20,0x48,0x8b,0x59,0x08,0x48,0x85,0xdb,0x74,0x38 };
		static const uint8_t broadcastSig[] = { 0x4c,0x8b,0xdc,0x57,0x41,0x54,0x41,0x56,0x48,0x81,0xec,0xa0,0x00,0x00,0x00 };
		if (memcmp(exe + 0x136bf30, removeSig, sizeof(removeSig)) ||
			memcmp(exe + 0x1358480, getSig, sizeof(getSig)) ||
			memcmp(exe + 0x8c4640, releaseSig, sizeof(releaseSig)) ||
			memcmp(exe + 0x8e0080, broadcastSig, sizeof(broadcastSig))) return -1;
		void* provider[2] = {};
		auto get = reinterpret_cast<void*(__fastcall*)(void*, void*)>(exe + 0x1358480);
		auto release = reinterpret_cast<void(__fastcall*)(void*)>(exe + 0x8c4640);
		auto remove = reinterpret_cast<uint64_t(__fastcall*)(void*, uint8_t)>(exe + 0x136bf30);
		auto broadcast = reinterpret_cast<void(__fastcall*)(void*, void*)>(exe + 0x8e0080);
		get(ui, provider);
		int completed = 0;
		__try
		{
			if (provider[0] && remove(bytes + 0x98, 1))
			{
				auto* vtable = *reinterpret_cast<void***>(provider[0]);
				reinterpret_cast<void(__fastcall*)(void*, void*)>(vtable[0x70 / sizeof(void*)])(provider[0], ui);
				USheikUITitleStorageInterface_OnDataRetrieved__DelegateSignature_Params params{};
				params.bSuccessful = true;
				params.Error.CallCode = params.Error.ErrorCode = -1;
				bytes[0x158] = 0;
				bytes[0x159] = 1;
				broadcast(bytes + 0x28, &params);
				completed = 1;
			}
		}
		__finally { release(provider); }
		return completed;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
}

static bool TryQueueNativeWalletQuery(USheikStoreSystem* store, USheikGameInstance* gi)
{
	__try
	{
		if (!store || !gi || !store->SheikWalletSystem ||
			!*reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(gi) + 0xb80)) return false;
		auto* target = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + 0x1442780;
		static const uint8_t signature[] = { 0x40,0x55,0x53,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,0x48,0x8d,0x6c,0x24,0xe1 };
		if (memcmp(target, signature, sizeof(signature))) return false;
		reinterpret_cast<void(__fastcall*)(void*)>(target)(store);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Native StoreSystem entitlements-query launcher (exe+0x143C180). Its
// completion handler (exe+0x142FE60) runs FUN_14143B790 to apply the granted
// entitlement list onto SheikWalletSystem's WalletToDataAssetMap and then sets
// the wallet ready flag at wallet+0x88. The boot-time query fails pre-auth
// ("User is not authenticated") and is never retried, so every
// IsWalletAssetUnlocked call fails forever — title card, store ownership and
// any entitlement-gated lobby panel stay empty.
static bool TryQueueNativeEntitlementsQuery(USheikStoreSystem* store)
{
	__try
	{
		if (!store || !store->SheikWalletSystem) return false;
		auto* target = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + 0x143c180;
		static const uint8_t signature[] = { 0x40,0x56,0x48,0x83,0xec,0x40,0x48,0x8b,0x05,0xb3,0xcc,0x22,0x04,0x48,0x8b,0xf1,0x48,0x8d,0x4c,0x24,0x58 };
		if (memcmp(target, signature, sizeof(signature))) return false;
		reinterpret_cast<void(__fastcall*)(void*)>(target)(store);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool IsNativeWalletReady(USheikStoreSystem* store)
{
	__try
	{
		return store && store->SheikWalletSystem &&
			*reinterpret_cast<const uint8_t*>(
				reinterpret_cast<const uint8_t*>(store->SheikWalletSystem) + 0x88) != 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// SyncOfflinePurchases (exe+0x143C180) early-outs while its pending-entitlement
// slot looks occupied: store+0x148/+0x150 is a TSharedPtr to the tracked task
// and the task's vtable[6] reports it still in flight. The boot query fails
// pre-auth ("User is not authenticated") and leaves a DEAD task in the slot,
// so every later call no-ops, the query never re-runs, and the wallet stays
// not-ready forever — title card, store ownership and entitlement-gated
// panels all hang. True when the slot is occupied but the task is done/dead.
static bool EntitlementTaskDeadLeaf(USheikStoreSystem* store)
{
	__try
	{
		auto* bytes = reinterpret_cast<uint8_t*>(store);
		if (*reinterpret_cast<void**>(bytes + 0x150) == nullptr) return false;
		auto* task = *reinterpret_cast<uint8_t**>(bytes + 0x148);
		if (!task) return true;
		auto** vt = *reinterpret_cast<void***>(task);
		if (!vt || !vt[6]) return true;
		return reinterpret_cast<char(__fastcall*)(void*)>(vt[6])(task) == 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}

// Drops the dead TSharedPtr slot so SyncOfflinePurchases queues a fresh query.
// Leaks the stale task's control block — bounded by the unstick counter.
static void ClearEntitlementTaskSlot(USheikStoreSystem* store)
{
	__try
	{
		auto* bytes = reinterpret_cast<uint8_t*>(store);
		*reinterpret_cast<void**>(bytes + 0x148) = nullptr;
		*reinterpret_cast<void**>(bytes + 0x150) = nullptr;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Keep the local crossplay SETTING on (USheikSavedSettings::bEnableCrossplay, +0x112; the owning
// pointer is USheikGameInstance+0x0C60). Restricted Matches read it through
// WBP_Sheik_Social_Settings_C::IsCrossplayEnabled and refuse with "Crossplay not enabled" /
// GN-00-1 while it is false, and the in-game row cannot change it (no platform privileges here).
// This runs on the job tick rather than a ProcessEvent hook on UpdateCrossPlayEnabledSetting,
// because that call is native->native: it never passes through ProcessEvent, so a hook there
// never fires (confirmed - the hook logged nothing while the game kept resolving false).
// Pairs with the params+0x20 pin in RewritePlayerNameLeaf: the setting and the published
// attribute must agree, or the join validation raises GN-00-1 instead.
static int ForceCrossplaySettingLeaf(void* gameInstance, unsigned* outPrev);   // SEH leaf, defined below

// FindLiveObject<USheikMatchmakingCallbacks>() hands back a class DEFAULT object
// ("Sheik.Default__SheikCallbacksManager.MatchmakingCallbacks"), whose internals are all null -
// calling StartMatchmaking on it returns false and JoinFoundMatchmakingServer silently does
// nothing, which looks exactly like a missing online session interface. The real one lives under
// the running engine: "Transient.GameEngine_*.SheikGameInstance_BP_C_*.CallbacksManager.
// MatchmakingCallbacks". Pick that: skip anything with "Default__" in its path.
static USheikMatchmakingCallbacks* LiveMatchmakingCallbacks()
{
	USheikMatchmakingCallbacks* best = nullptr;
	for (USheikMatchmakingCallbacks* c : UObject::FindObjects<USheikMatchmakingCallbacks>())
	{
		if (!c) continue;
		const std::string full = c->GetFullName();
		if (full.find("Default__") != std::string::npos) continue;
		if (full.find("Transient.") != std::string::npos) return c;   // the running instance
		if (!best) best = c;
	}
	return best;
}

// Game thread: run a custom-match request the launcher parked (see RVQueueCustomMatch).
// Creating and joining are the SAME native call - the only difference is whether
// bShouldCreateRestrictedGame is set. The backend reserves a custom server for the code on a
// create, and matches an existing reservation on a join; the game then travels there through its
// own flow (Browse -> LoadMap), exactly as it does for a public match.
// ---- what CustomMatch borrows from us ------------------------------------------------
//
// CustomMatch owns the lifecycle but may not touch UObjects. These do the engine work for it,
// on the game thread, from its Tick.
static bool InMatchWorld();   // defined further down
static void CloseGatePopups();                                    // ditto
static UObject* FindLiveByClassPath(const char* classPath);       // ditto
static UFunction* FindFunctionOn(UObject* obj, const char* name); // ditto

// The game's own StartMatchmaking on the live matchmaking object, in the mode given - the same call the
// menu's Play makes. Custom matches (CM_StartMatchmaking) and auto-queue (AutoQueue::Tick) both use it.
static bool NativeStartMatchmaking(const std::string& config, const std::string& code,
                                   int joinTimer, bool openToPublic, bool create)
{
	auto* mm = LiveMatchmakingCallbacks();
	if (!mm) { Say("CM: no live matchmaking callbacks"); return false; }
	static UFunction* fn = UObject::FindObject<UFunction>(
		"Function Sheik.SheikMatchmakingCallbacks.StartMatchmaking");
	if (!fn) { Say("CM: StartMatchmaking not found"); return false; }
	// The SDK's UFunction offsets are wrong on this build; ParmsSize is at +0xB6.
	const auto* rawFn = reinterpret_cast<const unsigned char*>(fn);
	const uint16_t parmsSize = *reinterpret_cast<const uint16_t*>(rawFn + 0xB6);
	if (parmsSize != sizeof(USheikMatchmakingCallbacks_StartMatchmaking_Params))
	{
		Say("CM: StartMatchmaking parameter block is " + std::to_string(parmsSize) +
			" bytes, not the known layout - not calling");
		return false;
	}
	static std::wstring wConfig, wCode;
	wConfig.assign(config.begin(), config.end());
	wCode.assign(code.begin(), code.end());
	USheikMatchmakingCallbacks_StartMatchmaking_Params p{};
	p.MatchConfig = FString(wConfig.c_str());
	p.bShouldCreateRestrictedGame = create;
	p.RestrictedSessionGameCode = FString(wCode.c_str());
	p.TimeToRestrictGameSession = joinTimer;
	p.RestrictedSessionOpenToPublic = openToPublic;
	const bool called = GuardedProcessEvent(mm, fn, &p);
	const bool accepted = called && p.ReturnValue;
	Say(std::string("CM: StartMatchmaking ") + config + " " + (create ? "create" : "join") +
		" code=" + code + " called=" + (called ? "yes" : "no") +
		" accepted=" + (accepted ? "yes" : "no") +
		" err=" + std::to_string((int)p.Error.ErrorCode));
	return accepted;
}

static bool CM_StartMatchmaking(const std::string& config, const std::string& code,
                                int joinTimer, bool openToPublic, bool create)
{
	const bool accepted = NativeStartMatchmaking(config, code, joinTimer, openToPublic, create);
	// Tell the launcher how it went, so its page shows the real result rather than guessing.
	Bridge::Send(std::string("CUSTOMMATCH_RESULT|") + (create ? "create" : "join") +
		"|" + code + "|" + (accepted ? "1" : "0"));
	return accepted;
}

static bool CM_IsMatchmaking()
{
	auto* mm = LiveMatchmakingCallbacks();
	return mm && mm->bIsInMatchmaking;
}

static void CM_Notice(const std::wstring& title, const std::wstring& body)
{
	Notice::Show(title, body);
}

static void InstallCustomMatchHooks()
{
	static bool done = false;
	if (done) return;
	done = true;
	CustomMatch::Hooks h{};
	h.StartMatchmaking  = &CM_StartMatchmaking;
	h.IsMatchmaking     = &CM_IsMatchmaking;
	h.Notice            = &CM_Notice;
	CustomMatch::Install(h);
}

// ---- self-test: the native Create flow with nobody at the keyboard -------------------------
//
// Only runs with -RVCMSelfTest=<plan> on the command line; a normal launch never reaches it.
// It does what a player's clicks do - the Social Settings "Create" button's own bound event, the
// game's own Create screen, that screen's own confirm through the real ProcessEvent hook - so a
// pass here is the native path passing, not a shortcut around it. Plans:
//   baseline   sit in the frontend, then quit              (does a plain exit survive?)
//   open-quit  open the Create screen, then quit           (does the screen alone poison GC?)
//   create     open it, confirm it, travel, play 30 s in the match, then quit
// Every step is logged as [SELFTEST]; the verdict is appended to %TEMP%\RVTester\cmselftest.txt.
static bool g_SelfTestSawSocialMenu = false;   // set by the ProcessEvent hook on ScreenSocialMenu::ShowScreen
static void FreeWatchArm(uintptr_t addr);     // defined near DllMain (dev free-watch)
static int32_t LiveMatchModeOptionCount();    // defined with the Match Mode row helpers
static std::string SelectedMatchModeConfig();  // ditto
static bool PatchExecuteConsoleCmd(const wchar_t* Cmd);   // defined further down (demoplay plan)
static void PlayDemoByName(const std::string& name);        // ditto: a file demo, or a streamed one
static void ReplayNoteDemoName(const std::string& name);   // ditto

static void SelfTestVerdict(const std::string& line)
{
	RVLog::Line("SELFTEST", line);
	wchar_t tmp[MAX_PATH] = {};
	GetTempPathW(MAX_PATH, tmp);
	const std::wstring dir = std::wstring(tmp) + L"RVTester";
	CreateDirectoryW(dir.c_str(), nullptr);
	HANDLE h = CreateFileW((dir + L"\\cmselftest.txt").c_str(), FILE_APPEND_DATA,
	                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
	                       FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	const std::string out = line + "\r\n";
	DWORD wrote = 0;
	WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &wrote, nullptr);
	CloseHandle(h);
}

// The host instance's invite code, handed to a joining instance through %TEMP%\RVTester\cmcode.txt.
static std::wstring SelfTestCodePath()
{
	wchar_t tmp[MAX_PATH] = {};
	GetTempPathW(MAX_PATH, tmp);
	return std::wstring(tmp) + L"RVTester\\cmcode.txt";
}

static void SelfTestWriteCode(const std::string& code)
{
	HANDLE h = CreateFileW(SelfTestCodePath().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
	                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	DWORD wrote = 0;
	WriteFile(h, code.data(), static_cast<DWORD>(code.size()), &wrote, nullptr);
	CloseHandle(h);
}

static std::string SelfTestReadCode()
{
	HANDLE h = CreateFileW(SelfTestCodePath().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
	                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return std::string();
	char buf[16] = {};
	DWORD got = 0;
	ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
	CloseHandle(h);
	return std::string(buf, got);
}

// A live picker on the Create screen by its widget name (JoinTimerToggle, MatchModeToggle): the
// one under Transient, not the WidgetTree template of the same name.
static UObject* SelfTestLiveToggle(const char* name)
{
	for (int32_t i = 0; i < UObject::GetGlobalObjects().Count(); ++i)
	{
		UObject* o = UObject::GetGlobalObjects().GetByIndex(i);
		if (!o || !o->Class || o->Class->GetName() != "WBP_Sheik_MultiToggle_C" || o->GetName() != name) continue;
		UObject* root = o;
		for (int hops = 0; root->Outer && hops < 16; ++hops) root = root->Outer;
		if (root->GetName() == "Transient") return o;
	}
	return nullptr;
}

// The running instance of a Blueprint class: under Transient, never the class default object and
// never the WidgetTree template of the same class.
static UObject* FindRunningByClassName(const char* className)
{
	for (int32_t i = 0; i < UObject::GetGlobalObjects().Count(); ++i)
	{
		auto* o = UObject::GetGlobalObjects().GetByIndex(i);
		if (!o || !o->Class || o->Class->GetName() != className) continue;
		const std::string full = o->GetFullName();
		if (full.find("Default__") != std::string::npos) continue;
		if (full.find("Transient.") == std::string::npos) continue;
		return o;
	}
	return nullptr;
}

// One console command through the engine's own ExecuteConsoleCommand (quit, disconnect).
static bool SelfTestConsole(const wchar_t* command)
{
	auto* sys = UObject::FindObject<UKismetSystemLibrary>();
	UFunction* fn = sys ? FindFunctionOn(sys, "ExecuteConsoleCommand") : nullptr;
	UObject* ctx = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
	if (!fn || !ctx) return false;
	UKismetSystemLibrary_ExecuteConsoleCommand_Params p{};
	p.WorldContextObject = ctx;
	p.Command = FString(command);
	return GuardedProcessEvent(sys, fn, &p);
}

static void SelfTestQuit()
{
	if (!SelfTestConsole(L"quit")) { SelfTestVerdict("could not find ExecuteConsoleCommand - quitting the process"); ExitProcess(0); }
}

// The Create screen's Match Mode panel (WBP_Sheik_RestrictedMatchCreationDetails) fetches the
// matchmaking config list ONCE, in its construct event (ubergraph +0x15..+0x117:
// GetListOfMatchmakingConfigs -> MatchConfigs -> SetupMatchConfigOptions). The HUD builds the panel
// at frontend load, before the list has downloaded, so its cached MatchConfigs never holds a
// bRestricted row, and each later activation (+0x252: SetupMatchConfigOptions over that cache)
// builds an empty Match Mode row - "No Options", then a blank MatchConfig on Create. That is why
// playing a match and coming back "fixed" it: the second frontend builds the panel after the list
// exists. So as the Create screen is shown, the panel runs its own construct once more: the game's
// own fetch and its own row build. Nothing is filled or written by us.
static void RefetchCreateScreenConfigs()
{
	if (BisectOff("refetch")) return;
	bool listHasRestricted = false;
	if (USheikMatchmakingCallbacks* mm = LiveMatchmakingCallbacks())
		for (int32_t i = 0; i < mm->MatchmakingConfigs.Count(); ++i)
			if (mm->MatchmakingConfigs[i].bRestricted) { listHasRestricted = true; break; }
	if (!listHasRestricted)
	{
		Say("CM: the matchmaking config list has no restricted rows yet - Create screen left as built");
		return;
	}
	int refreshed = 0;
	for (int32_t i = 0; i < UObject::GetGlobalObjects().Count(); ++i)
	{
		UObject* o = UObject::GetGlobalObjects().GetByIndex(i);
		if (!o || !o->Class || o->Class->GetName() != "WBP_Sheik_RestrictedMatchCreationDetails_C") continue;
		const std::string full = o->GetFullName();
		if (full.find("Default__") != std::string::npos || full.find("Transient.") == std::string::npos) continue;
		UFunction* construct = FindFunctionOn(o, "ConstructOnlyOnce");
		// ParmsSize is at +0xB6 on this build; the construct event takes nothing.
		if (!construct || *reinterpret_cast<const uint16_t*>(reinterpret_cast<const char*>(construct) + 0xB6) != 0)
			continue;
		if (GuardedProcessEvent(o, construct, nullptr)) ++refreshed;
	}
	Say("CM: Create screen panels re-fetched the matchmaking configs: " + std::to_string(refreshed));
}

static void TickCustomMatchSelfTest()
{
	static const wchar_t* arg = TestArg(L"-RVCMSelfTest=");
	if (!arg) return;
	static const std::wstring plan = [] {
		std::wstring v(arg + wcslen(L"-RVCMSelfTest="));
		const size_t end = v.find_first_of(L" \"");
		return end == std::wstring::npos ? v : v.substr(0, end);
	}();
	const std::string planA(plan.begin(), plan.end());

	enum Step { WaitFrontend, PressCreate, WaitScreen, Confirm, WaitMatch, InMatch, Quitting, Done, SocialOpen, BackAtMenu };
	static Step step = WaitFrontend;
	static ULONGLONG stepAt = 0, frontendSince = 0;
	static std::string code;
	const bool isJoin = planA == "join";
	const char* screenClass = isJoin ? "WBP_Sheik_ScreenJoinRestrictedMatch_C" : "WBP_Sheik_ScreenStartRestrictedMatch_C";
	const ULONGLONG now = GetTickCount64();
	if (!stepAt) { stepAt = now; SelfTestVerdict("START plan=" + planA); }
	auto go = [&](Step s, const std::string& note) {
		step = s; stepAt = now;
		SelfTestVerdict("step " + std::to_string((int)s) + ": " + note);
	};
	auto fail = [&](const std::string& why) {
		SelfTestVerdict("FAIL plan=" + planA + ": " + why);
		go(Quitting, "quitting after a failure");
		SelfTestQuit();
	};
	const ULONGLONG inStep = now - stepAt;

	switch (step)
	{
	case WaitFrontend:
		// The frontend is up when the Social Settings widget and the live matchmaking object exist.
		if (InMatchWorld() || !FindRunningByClassName("WBP_Sheik_Social_Settings_C") ||
			!LiveMatchmakingCallbacks())
		{
			frontendSince = 0;
			if (inStep > 240000) fail("the frontend never came up");
			return;
		}
		if (!frontendSince) frontendSince = now;
		if (now - frontendSince < 20000) return;   // let the menus settle, as a player would
		if (planA == "baseline") { go(Quitting, "frontend settled - quitting without opening anything"); SelfTestQuit(); return; }
		if (planA == "demoplay")
		{
			// Replay streaming test: play -RVCMSelfTestReplay=<session> from whatever streamer the
			// Engine.ini names (the HTTP one in the test), then leave the viewer alone.
			const wchar_t* r = TestArg(L"-RVCMSelfTestReplay=");
			std::wstring name = r ? std::wstring(r + wcslen(L"-RVCMSelfTestReplay=")) : L"";
			name = name.substr(0, name.find_first_of(L" \""));
			// -RVCMSelfTestStream: ask for the HTTP streamer on this playback only, as the real stream playback does.
			if (TestArg(L"-RVCMSelfTestStream")) name += L" ReplayStreamerOverride=HttpNetworkReplayStreaming";
			ReplayNoteDemoName(std::string(name.begin(), name.end()));
			++t_RVOwnCall;
			PlayDemoByName(std::string(name.begin(), name.end()));
			--t_RVOwnCall;
			go(Done, "demoplay " + std::string(name.begin(), name.end()));
			return;
		}
		if (planA.rfind("social-", 0) == 0) { g_SelfTestSawSocialMenu = false; go(SocialOpen, "opening the Social menu"); return; }
		if (planA == "solo" || planA == "solo-long")
		{
			// An ordinary public Solos search straight from the main menu - no custom match at all.
			// solo-long stays past the barge launch, so the match really starts (warm spare hand-over test).
			// -RVCMSelfTestMode=<config> queues another mode the same way (battleroyale-duo for team tests).
			std::string mode = "battleroyale-solo";
			if (const wchar_t* mm = TestArg(L"-RVCMSelfTestMode="))
			{
				std::wstring v(mm + wcslen(L"-RVCMSelfTestMode="));
				v = v.substr(0, v.find_first_of(L" \""));
				if (!v.empty()) mode.assign(v.begin(), v.end());
			}
			const bool ok = CM_StartMatchmaking(mode, "", 0, false, false);
			go(WaitMatch, "started ordinary " + mode + " matchmaking -> " + (ok ? "accepted" : "REFUSED"));
			return;
		}
		go(PressCreate, "frontend settled");
		return;

	case SocialOpen:
	{
		// The way a player gets there: the Social menu, through the HUD's own navigator. A call that
		// "succeeds" proves nothing - only the game's own ScreenSocialMenu::ShowScreen (seen by the
		// ProcessEvent hook) counts as opened. The navigator's name format is not known, so try the
		// candidates one at a time, 2 s apart.
		static int attempt = 0;
		static ULONGLONG nextTry = 0;
		static ULONGLONG openedAt = 0;
		if (!g_SelfTestSawSocialMenu)
		{
			// The HUD's own navigator does not open it under any asset name (tried 10 forms,
			// 2026-10-26), so press the key the top bar shows for it, P, into the game's own window.
			// Posted, not sent through the desktop: it does not need focus and types nowhere else.
			if (now < nextTry) return;
			if (attempt >= 4) { fail("pressing P never opened the Social menu"); return; }
			++attempt;
			nextTry = now + 3000;
			HWND wnd = nullptr;
			EnumWindows([](HWND h, LPARAM out) -> BOOL {
				DWORD pid = 0;
				GetWindowThreadProcessId(h, &pid);
				char cls[64] = {};
				GetClassNameA(h, cls, sizeof(cls));
				if (pid == GetCurrentProcessId() && strcmp(cls, "UnrealWindow") == 0 && IsWindowVisible(h))
				{
					*reinterpret_cast<HWND*>(out) = h;
					return FALSE;
				}
				return TRUE;
			}, reinterpret_cast<LPARAM>(&wnd));
			if (!wnd) { SelfTestVerdict("no game window found yet"); return; }
			const UINT scan = MapVirtualKeyW('P', MAPVK_VK_TO_VSC);
			PostMessageW(wnd, WM_KEYDOWN, 'P', 1 | (scan << 16));
			PostMessageW(wnd, WM_KEYUP, 'P', 1 | (scan << 16) | (1u << 30) | (1u << 31));
			SelfTestVerdict("pressed P in the game window");
			return;
		}
		if (!openedAt)
		{
			openedAt = now;
			SelfTestVerdict("the game showed its Social menu");
		}
		if (now - openedAt < 3000) return;
		// Select the Settings tab, as a click on it does: step through the tab indexes until the
		// menu's switcher shows its Settings page.
		static bool tabbed = false;
		if (!tabbed)
		{
			tabbed = true;
			auto* menu = static_cast<UWBP_Sheik_ScreenSocialMenu_C*>(FindRunningByClassName("WBP_Sheik_ScreenSocialMenu_C"));
			UFunction* sel = menu ? FindFunctionOn(menu, "TabSelected_CB") : nullptr;
			if (!sel || !menu->SocialWidgetSwitcher || !menu->SettingsWBP)
			{
				fail(std::string("the Social menu's tab switch is missing: menu=") + (menu ? "yes" : "no") +
					" TabSelected_CB=" + (sel ? "yes" : "no") +
					" switcher=" + (menu && menu->SocialWidgetSwitcher ? "yes" : "no") +
					" SettingsWBP=" + (menu && menu->SettingsWBP ? "yes" : "no"));
				return;
			}
			int picked = -1;
			for (int idx = 0; idx < 6 && picked < 0; ++idx)
			{
				UWBP_Sheik_ScreenSocialMenu_C_TabSelected_CB_Params tp{};
				tp.TabIndex = idx;
				GuardedProcessEvent(menu, sel, &tp);
				if (menu->SocialWidgetSwitcher->GetActiveWidget() == reinterpret_cast<UWidget*>(menu->SettingsWBP)) picked = idx;
			}
			SelfTestVerdict(picked >= 0 ? "selected the Social menu's Settings tab (index " + std::to_string(picked) + ")"
			                            : std::string("could not find the Settings tab"));
			// Watch this exact Social_Settings instance: the purge crash names its class.
			char at[48];
			snprintf(at, sizeof(at), "0x%llx", (unsigned long long)reinterpret_cast<uintptr_t>(menu->SettingsWBP));
			SelfTestVerdict(std::string("watching Social_Settings at ") + at);
			FreeWatchArm(reinterpret_cast<uintptr_t>(menu->SettingsWBP));
			return;
		}
		if (now - openedAt < 10000) return;
		if (planA == "social-play")
		{
			// No custom match at all: an ordinary Solos search after the Social menu was open.
			const bool ok = CM_StartMatchmaking("battleroyale-solo", "", 0, false, false);
			go(WaitMatch, std::string("started ordinary Solos matchmaking -> ") + (ok ? "accepted" : "REFUSED"));
			return;
		}
		go(PressCreate, "the Social menu's Settings tab has been showing");
		return;
	}

	case PressCreate:
	{
		// Social Settings > Create (or > Join): the button's own bound event, as a click raises it.
		auto* settings = static_cast<UWBP_Sheik_Social_Settings_C*>(
			FindRunningByClassName("WBP_Sheik_Social_Settings_C"));
		UFunction* press = settings ? FindFunctionOn(settings, isJoin
			? "BndEvt__RestrictedMatchJoin_K2Node_ComponentBoundEvent_8_OnStateChangeEventWithUserIndex__DelegateSignature"
			: "BndEvt__RestrictedMatchCreate_K2Node_ComponentBoundEvent_6_OnStateChangeEventWithUserIndex__DelegateSignature") : nullptr;
		if (!press) { fail("the Social Settings button event is missing"); return; }
		// Both events share the same { UIGUI_WidgetBase* Widget; int32 UserIndex; } parameters.
		UWBP_Sheik_Social_Settings_C_BndEvt__RestrictedMatchCreate_K2Node_ComponentBoundEvent_6_OnStateChangeEventWithUserIndex__DelegateSignature_Params p{};
		p.Widget = reinterpret_cast<UIGUI_WidgetBase*>(isJoin ? settings->RestrictedMatchJoin : settings->RestrictedMatchCreate);
		p.UserIndex = 0;
		const bool ok = GuardedProcessEvent(settings, press, &p);
		go(WaitScreen, std::string("pressed Social Settings > ") + (isJoin ? "Join" : "Create") + " -> " +
			(ok ? "called" : "FAULTED"));
		return;
	}

	case WaitScreen:
		if (!FindRunningByClassName(screenClass))
		{
			if (inStep > 15000) fail(std::string("the game never opened ") + screenClass);
			return;
		}
		if (inStep < 5000) return;   // the screen builds its rows after ShowScreen
		if (!isJoin)
			SelfTestVerdict("Match Mode row holds " + std::to_string(LiveMatchModeOptionCount()) + " option(s)");
		if (planA == "open-quit") { go(Quitting, "Create screen is up - quitting with it open"); SelfTestQuit(); return; }
		if (planA == "create-touch")
		{
			// What a player does on this screen: step the Join Timer and the Match Mode with the
			// arrows. Each arrow is the picker's own button event.
			for (const char* name : { "JoinTimerToggle", "MatchModeToggle" })
			{
				UObject* t = SelfTestLiveToggle(name);
				auto* mt = static_cast<UWBP_Sheik_MultiToggle_C*>(t);
				SelfTestVerdict(std::string(name) + (t ? " holds " + std::to_string(mt->Options.Count()) + " option(s)" : " not found"));
				UFunction* right = t ? FindFunctionOn(t,
					"BndEvt__ArrowRightButton_K2Node_ComponentBoundEvent_0_OnButtonClickedEvent__DelegateSignature") : nullptr;
				const int clicks = std::string(name) == "JoinTimerToggle" ? 4 : 1;
				for (int i = 0; right && i < clicks; ++i) GuardedProcessEvent(t, right, nullptr);
				if (right) SelfTestVerdict(std::string("clicked ") + name + " right x" + std::to_string(clicks) +
					", now holds " + std::to_string(mt->Options.Count()) + " option(s)");
			}
		}
		go(Confirm, "the game's Create screen is up");
		return;

	case Confirm:
	if (isJoin)
	{
		// The host writes its code to cmcode.txt; this is the code a player would type. The Join
		// screen's own confirm then relays to Social Settings exactly as its button does.
		const std::string typed = SelfTestReadCode();
		if (typed.size() != 6)
		{
			if (inStep > 240000) fail("no host code appeared in cmcode.txt");
			return;
		}
		UObject* screen = FindRunningByClassName(screenClass);
		UFunction* fn = screen ? FindFunctionOn(screen, "HandleJoinRestrictedMatchConfirmed") : nullptr;
		if (!fn) { fail("HandleJoinRestrictedMatchConfirmed is missing"); return; }
		// FString InviteCode @0, FString MatchConfig @0x10
		const uint16_t parmsSize = *reinterpret_cast<const uint16_t*>(reinterpret_cast<const char*>(fn) + 0xB6);
		if (parmsSize != 0x20) { fail("join parameter block is " + std::to_string(parmsSize) + " bytes, expected 32"); return; }
		// In engine memory, as the screen's own call has it: the game frees it with its allocator.
		const std::wstring wCode(typed.begin(), typed.end());
		alignas(8) unsigned char parms[0x20] = {};
		if (!SetEngineFString(parms, wCode.c_str(), static_cast<int32_t>(wCode.size()) + 1))
		{
			fail("could not build the invite code string");
			return;
		}
		const bool ok = GuardedProcessEvent(screen, fn, parms);
		code = typed;
		go(WaitMatch, "confirmed Join code=" + code + " -> " + (ok ? "called" : "FAULTED") +
			", CustomMatch state=" + CustomMatch::StateName(CustomMatch::Current()));
		return;
	}
	else
	{
		// Press the panel's own "Create Match" button event, as a click does: the game then reads its
		// own code, timer and Match Mode row (GetRestrictedMatchDetails) and raises the confirm.
		UObject* panel = FindRunningByClassName("WBP_Sheik_RestrictedMatchCreationDetails_C");
		UFunction* press = nullptr;
		for (UClass* c = panel ? panel->Class : nullptr; c && !press; c = static_cast<UClass*>(c->SuperField))
			for (UField* f = c->Children; f; f = f->Next)
				if (f->GetName().rfind("BndEvt__Button_CreateMatch", 0) == 0) { press = static_cast<UFunction*>(f); break; }
		if (!press) { fail("the Create Match button event is missing"); return; }
		const uint16_t parmsSize = *reinterpret_cast<const uint16_t*>(reinterpret_cast<const char*>(press) + 0xB6);
		alignas(8) unsigned char parms[64] = {};
		if (parmsSize > sizeof(parms)) { fail("Create Match event takes " + std::to_string(parmsSize) + " bytes"); return; }
		const bool ok = GuardedProcessEvent(panel, press, parmsSize ? parms : nullptr);
		code = CustomMatch::CurrentCode();
		if (code.size() == 6) SelfTestWriteCode(code);   // for a joining instance to "type"
		go(WaitMatch, std::string("pressed Create Match -> ") + (ok ? "called" : "FAULTED") +
			", CustomMatch state=" + CustomMatch::StateName(CustomMatch::Current()) + " code=" + code);
		return;
	}

	case WaitMatch:
		if (InMatchWorld()) { go(InMatch, std::string("ARRIVED in the match, CustomMatch state=") + CustomMatch::StateName(CustomMatch::Current())); return; }
		if (planA != "social-play" && planA != "solo" && planA != "solo-long" && !CustomMatch::Busy() && inStep > 15000)
		{
			fail("CustomMatch went back to Idle without travelling (see the [CM] lines)");
			return;
		}
		if (inStep > 200000) fail("no arrival in the match after 200 s");
		return;

	case InMatch:
		if (!InMatchWorld()) { fail("left the match world unexpectedly"); return; }
		if (planA == "create-return" && inStep >= 10000)
		{
			// Leave the custom match the way a player does, and see what mode the menu is left on.
			go(BackAtMenu, std::string("leaving the match -> ") + (SelfTestConsole(L"disconnect") ? "disconnect sent" : "FAILED"));
			return;
		}
		// A host stays long enough for a joining instance to arrive in the same match.
		// -RVCMSelfTestStay=<seconds> stays longer (a whole short match for the replay tests).
		static const ULONGLONG stayMs = [] {
			const wchar_t* s = TestArg(L"-RVCMSelfTestStay=");
			return s ? 1000ull * _wtoi(s + wcslen(L"-RVCMSelfTestStay=")) : 0ull;
		}();
		if (inStep < (stayMs ? stayMs : planA == "host" ? 180000ull : planA == "solo-long" ? 120000ull : 30000ull)) return;
		SelfTestVerdict("PASS plan=" + planA + ": " + (isJoin ? "joined " : "created ") + code +
			", travelled, and stayed in the match");
		go(Quitting, "quitting from inside the match");
		SelfTestQuit();
		return;

	case BackAtMenu:
	{
		if (InMatchWorld()) { if (inStep > 60000) fail("never got back to the menu"); return; }
		if (inStep < 20000) return;   // the menu settles, and the mode check runs every 2 s
		USheikMatchmakingCallbacks* mm = LiveMatchmakingCallbacks();
		const std::string cur = mm ? NarrowFStr(mm->CurrentMatchConfig) : std::string("(no matchmaking object)");
		const bool regular = mm && cur.size() > 1 && cur.find("-restricted") == std::string::npos;
		SelfTestVerdict(std::string(regular ? "PASS" : "FAIL") + " plan=" + planA + ": back at the menu the current mode is '" + cur + "'");
		go(Quitting, "quitting from the menu");
		SelfTestQuit();
		return;
	}

	case Quitting:
		if (inStep > 30000) { SelfTestVerdict("quit did not finish in 30 s"); go(Done, "gave up waiting for the quit"); }
		return;
	case Done:
	default:
		return;
	}
}

// Game thread, every tick. The launcher's requests arrive on the bridge thread into the locked
// mailbox (RVQueueCustomMatch); this is where they are handed to CustomMatch, which is not
// thread-safe and is only ever touched from here and from the ProcessEvent hook.
static void TickCustomMatchRequest()
{
	InstallCustomMatchHooks();

	if (g_CreateRowsAttachAt && GetTickCount64() >= g_CreateRowsAttachAt && TicksAreQuiet())
	{
		g_CreateRowsAttachAt = 0;
		if (UWBP_Sheik_MultiToggle_C* mm = LiveMatchModeRow())
			StatsOverlay::AttachCreateScreenRows(mm);
		else
			Say("CM: Create screen shown, but no live Match Mode row to put the custom match rows under");
	}

	std::string config, code;
	int joinTimer = 0;
	bool openToPublic = false, create = false;
	if (TakePendingCustomMatch(config, code, joinTimer, openToPublic, create))
	{
		std::string why;
		if (!CustomMatch::Request(create ? CustomMatch::Kind::Create : CustomMatch::Kind::Join,
		                         CustomMatch::Origin::Launcher, config, code, joinTimer,
		                         openToPublic, &why))
			Bridge::Send(std::string("CUSTOMMATCH_RESULT|") + (create ? "create" : "join") +
				"|" + code + "|0");
	}

	// Arrival and return are read off the world we are in, rather than trusted to callbacks:
	// the engine's own travel callbacks fire before the world exists.
	// A NEW world, not just a different kind: a custom travel that fails lands back on a fresh
	// frontend (menu -> menu), and keying on match/not-match missed it, leaving CustomMatch in
	// Traveling - and every Create/Join refused as busy - until its 2-minute timeout.
	// A new world is classified only once it has settled for 3 s: a match world can exist a moment
	// before its game state replicates, and reading it early would call a good arrival "frontend".
	static const void* s_world = nullptr;
	static ULONGLONG s_worldSince = 0;
	static int s_reported = -1;   // what CustomMatch was last told: 1 match, 0 frontend
	const ULONGLONG nowW = GetTickCount64();
	const void* world = UWorld::GWorld ? static_cast<const void*>(UWorld::GWorld[0]) : nullptr;
	if (world && world != s_world)
	{
		if (!s_world) s_reported = InMatchWorld() ? 1 : 0;   // the first world: nothing to report
		else s_reported = -1;
		s_world = world;
		s_worldSince = nowW;
	}
	if (s_world && nowW - s_worldSince > 3000)
	{
		const int inMatch = InMatchWorld() ? 1 : 0;
		if (inMatch != s_reported)
		{
			CustomMatch::OnWorldLoaded(inMatch == 1);
			s_reported = inMatch;
		}
	}

	CustomMatch::Tick(GetTickCount64());
	TickCustomMatchSelfTest();
}

// Read-only probe of the NATIVE privilege API, to find out why crossplay resolves false.
// UpdateCrossPlayEnabledSetting (0x141338AC0) computes
//     crossplay = (SavedSettings->bEnableCrossplay != 0) AND Privilege(ESheikUserPrivilege::CrossPlay)
// and the privilege side is a TMap lookup the platform layer fills (0x140BE6A60). This asks the
// game's own supported API what it thinks, via ProcessEvent - no patching, nothing written.
//   HasUserPrivilege(CrossPlay)     -> bool
//   RequestUserPrivilege(CrossPlay) -> async proxy; OnSuccess/OnFailure carry
//                                      ESheikUserPrivilegeResult
//                                      {0 NoFailures, 1 PrivilegeBlocked,
//                                       2 AgeRestricted, 3 IdentityInterfaceMissing}
// Runs once per launch, as soon as the statics object exists.
static void ProbeUserPrivilegesOnce()
{
	static bool done = false;
	if (done) return;
	static UFunction* s_FnHas = UObject::FindObject<UFunction>(
		"Function Sheik.SheikBlueprintStatics.HasUserPrivilege");
	static UFunction* s_FnReq = UObject::FindObject<UFunction>(
		"Function Sheik.RequestUserPriviligeCallbackProxy.RequestUserPrivilege");
	USheikBlueprintStatics* bps = nullptr;
	for (USheikBlueprintStatics* b : UObject::FindObjects<USheikBlueprintStatics>())
		if (b) { bps = b; break; }
	if (!bps) return;          // statics object not up yet - try again next tick
	done = true;

	std::string line = "PRIVPROBE ";
	if (s_FnHas)
	{
		for (int p = 0; p <= 2; ++p)   // Multiplayer, CrossPlay, Communications
		{
			struct { uint8_t Type; bool R; } sp{};
			sp.Type = static_cast<uint8_t>(p);
			const char* nm = (p == 0 ? "Multiplayer" : p == 1 ? "CrossPlay" : "Communications");
			line += std::string(nm) + "=";
			line += GuardedProcessEvent(bps, s_FnHas, &sp) ? (sp.R ? "YES " : "no ") : "ERR ";
		}
	}
	else line += "HasUserPrivilege=missing ";

	// Fire the async request for CrossPlay. Its proxy reports through OnSuccess/OnFailure;
	// we log that the request was accepted here and read the result from the game's own log.
	line += "| RequestUserPrivilege(CrossPlay)=";
	if (s_FnReq)
	{
		UObject* cdo = s_FnReq->Outer;   // static: call on the proxy class's default object
		struct { uint8_t InPrivilegeType; uint8_t pad[7]; void* R; } rp{};
		rp.InPrivilegeType = 1;          // ESheikUserPrivilege::CrossPlay
		line += (cdo && GuardedProcessEvent(cdo, s_FnReq, &rp))
			? (rp.R ? "proxy-created" : "returned-null") : "ERR";
	}
	else line += "missing";
	Say(line);
}

// Decisive test for the zero-patching design: does the NATIVE StartMatchmaking accept a
// restricted (custom) match, or does it re-check the platform privilege the way the Settings
// widget does? The widget gate (ShouldDisableRestrictedMatchCreateandJoinButtons ->
// IsCrossplayEnabled) is in Blueprint, NOT in this function - if StartMatchmaking goes through,
// custom matches can be driven from our own UI with no patching and no gated widget.
// Only runs with -RVProbeRestricted on the command line, so normal play never triggers it.
static void ProbeRestrictedMatchOnce(const ULONGLONG now)
{
	static bool done = false;
	static ULONGLONG firstSeen = 0;
	if (done) return;
	static const bool wanted = TestArg(L"-RVProbeRestricted") != nullptr;
	if (!wanted) { done = true; return; }

	auto* mm = LiveMatchmakingCallbacks();
	if (!mm) return;
	if (!firstSeen) { firstSeen = now; return; }
	if (now - firstSeen < 15000) return;   // let login / config fetch settle first
	// The SHEIK online session interface StartMatchmaking needs is not there at boot, but the
	// game DOES matchmake later - so retry rather than concluding from one early call. Every
	// 10s up to 12 times (~2 min), logging each attempt, and stop as soon as one succeeds.
	static int attempt = 0;
	static ULONGLONG nextTry = 0;
	if (now < nextTry) return;
	nextTry = now + 10000;
	if (++attempt > 12) { done = true; Say("MMPROBE gave up after 12 attempts over ~2 min"); return; }

	// Which object are we actually calling? A class default object has null internals, which would
	// make StartMatchmaking fail exactly the way a missing session interface does. Enumerate every
	// instance so the live one can be told apart from the CDO.
	{
		std::string objs;
		for (USheikMatchmakingCallbacks* c : UObject::FindObjects<USheikMatchmakingCallbacks>())
			if (c) objs += std::string(c->GetFullName()) + " | ";
		Say("MMPROBE callbacks objects: " + (objs.empty() ? std::string("none") : objs));
		Say(std::string("MMPROBE using='") + mm->GetFullName() + "'");
	}
	static UFunction* fn = UObject::FindObject<UFunction>(
		"Function Sheik.SheikMatchmakingCallbacks.StartMatchmaking");
	if (!fn)
	{
		// Fall back to a scan: the exact object path can differ from the SDK's spelling.
		for (UFunction* f : UObject::FindObjects<UFunction>())
		{
			if (!f) continue;
			const std::string n = f->GetName();
			if (n == "StartMatchmaking") { fn = f; break; }
		}
		Say(std::string("MMPROBE path lookup failed; scan found=") + (fn ? "yes" : "no"));
	}
	if (!fn) { Say("MMPROBE StartMatchmaking UFunction NOT FOUND at all"); return; }
	// Identify exactly which UFunction we got, and whether its reflected params are intact.
	// NumParms > 0 with ParmsSize == 0 would mean the offsets are wrong, not that it is a stub.
	Say("MMPROBE fn='" + std::string(fn->GetFullName()) + "' NumParms=" +
		std::to_string((int)fn->NumParms) + " ParmsSize=" + std::to_string((int)fn->ParmsSize) +
		" RetOff=" + std::to_string((int)fn->ReturnValueOffset) +
		" Flags=0x" + [&]{ char b[16]; sprintf_s(b, "%08X", fn->FunctionFlags); return std::string(b); }());
	// The SDK's PRE-DEFINED UFunction offsets are wrong for this build - reading them gives
	// FunctionFlags=0, which no live UFunction has. Measured on the real object instead:
	//     +0xB0 FunctionFlags (0x04420401)   +0xB6 ParmsSize (61 = 0x3D)
	//     +0xB8 ReturnValueOffset (60 = 0x3C)
	// Both ParmsSize and ReturnValueOffset independently match the SDK's params struct
	// (ReturnValue sits at 0x3C), so the blob layout below is the right one.
	const auto* raw = reinterpret_cast<const unsigned char*>(fn);
	const uint16_t parmsSize = *reinterpret_cast<const uint16_t*>(raw + 0xB6);
	const uint16_t retOffset = *reinterpret_cast<const uint16_t*>(raw + 0xB8);
	Say("MMPROBE verified ParmsSize=" + std::to_string(parmsSize) +
		" ReturnValueOffset=" + std::to_string(retOffset));
	if (parmsSize != sizeof(USheikMatchmakingCallbacks_StartMatchmaking_Params) ||
		retOffset != offsetof(USheikMatchmakingCallbacks_StartMatchmaking_Params, ReturnValue))
	{
		Say("MMPROBE aborting - blob layout does not match this build (expected " +
			std::to_string((int)sizeof(USheikMatchmakingCallbacks_StartMatchmaking_Params)) +
			"/" + std::to_string((int)offsetof(USheikMatchmakingCallbacks_StartMatchmaking_Params, ReturnValue)) + ")");
		return;
	}

	static std::wstring cfg = L"battleroyale-solo-restricted";
	static std::wstring code = L"AUTO01";
	USheikMatchmakingCallbacks_StartMatchmaking_Params p{};
	p.MatchConfig = FString(cfg.c_str());
	p.bShouldCreateRestrictedGame = true;
	p.RestrictedSessionGameCode = FString(code.c_str());
	p.TimeToRestrictGameSession = 600;
	p.RestrictedSessionOpenToPublic = false;

	const bool called = GuardedProcessEvent(mm, fn, &p);
	Say("MMPROBE attempt " + std::to_string(attempt) +
		": called=" + (called ? "yes" : "NO") +
		" returned=" + (p.ReturnValue ? "TRUE" : "false") +
		" errCode=" + std::to_string((int)p.Error.ErrorCode) +
		" inMatchmaking=" + (mm->bIsInMatchmaking ? "1" : "0"));
	if (p.ReturnValue)
	{
		done = true;
		Say("MMPROBE SUCCESS - native StartMatchmaking accepted a restricted match");
	}
}

// The zero-patching route to a custom match. Native StartMatchmaking cannot be used: it needs the
// SHEIK online session interface, which is null behind the backend (0x14143CEB0 bails to
// 0x14143E26B "Can't find online session interface"), and the same missing interface is why every
// user privilege reads false. But travel does NOT go through that interface - the game reaches a
// match by reading USheikMatchmakingCallbacks::FoundGameIpPort and calling
// JoinFoundMatchmakingServer(). Both are reflected and the property offsets are already proven by
// shipped code that reads FoundGameIpPort successfully.
// So: the backend reserves the custom server (done, proven), and the client travels to it here.
// Nothing is patched - a property write and a native UFunction call through ProcessEvent.
// -RVProbeTravel=<ip:port> proves the travel half on its own.
static void ProbeDirectTravelOnce(const ULONGLONG now)
{
	static bool done = false;
	static ULONGLONG firstSeen = 0;
	if (done) return;
	static std::wstring target = []{
		const wchar_t* c = TestArg(L"-RVProbeTravel=");
		if (!c) return std::wstring();
		std::wstring v(c + wcslen(L"-RVProbeTravel="));
		const size_t sp = v.find_first_of(L" \t");
		if (sp != std::wstring::npos) v.resize(sp);
		return v;
	}();
	if (target.empty()) { done = true; return; }

	auto* mm = LiveMatchmakingCallbacks();
	if (!mm) return;
	if (!firstSeen) { firstSeen = now; return; }
	if (now - firstSeen < 20000) return;   // let the frontend finish coming up
	done = true;

	static UFunction* fn = UObject::FindObject<UFunction>(
		"Function Sheik.SheikMatchmakingCallbacks.JoinFoundMatchmakingServer");
	if (!fn) { Say("TRAVELPROBE JoinFoundMatchmakingServer not found"); return; }
	// ParmsSize at the measured offset (+0xB6); this one takes no parameters, so expect 0.
	const uint16_t parms = *reinterpret_cast<const uint16_t*>(
		reinterpret_cast<const unsigned char*>(fn) + 0xB6);

	static std::wstring ipport = target;
	mm->FoundGameIpPort = FString(ipport.c_str());
	Say("TRAVELPROBE set FoundGameIpPort='" +
		std::string(ipport.begin(), ipport.end()) + "' ParmsSize=" + std::to_string(parms) +
		" - calling JoinFoundMatchmakingServer");
	const bool ok = GuardedProcessEvent(mm, fn, nullptr);
	Say(std::string("TRAVELPROBE JoinFoundMatchmakingServer called=") + (ok ? "yes" : "NO"));
}

// The Restricted Matches graph reads the party manager's CACHED crossplay value, which is why no
// gate function shows up in a ProcessEvent trace when the buttons refuse. Where it comes from:
//   USheikPartyManager::UpdateCrossPlayEnabledSetting (0x141338AC0) computes
//       crossplay = (SavedSettings->bEnableCrossplay != 0) AND Privilege(CrossPlay)
//   and passes it as the 7th argument to 0x141339C00, which stores it:
//       mov eax, [rsp+0xd0]  ;  mov dword ptr [rsi+0xb44], eax
// The privilege half is always false here (no platform behind the backend - measured:
// Multiplayer=no CrossPlay=no Communications=no), so the cache sits at 0 forever.
// Every player is PC on one backend, so the platform difference it describes cannot arise.
// Write the cached value, the same way the title-storage retrieval flag (+0x159) is written.
// This is a data write to a game object, not a code patch.
// SEH leaf: no C++ objects may live alongside __try (C2712).
static int WritePartyManagerCrossplay(void* pm, int32_t* was)
{
	__try
	{
		auto* cached = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(pm) + 0xB44);
		*was = *cached;
		if (*cached != 1) *cached = 1;
		return 1;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static void TickCachedCrossplay(const ULONGLONG now)
{
	static ULONGLONG next = 0;
	static bool logged = false;
	if (now < next) return;
	next = now + 2000;
	USheikPartyManager* pm = FindLiveObject<USheikPartyManager>();
	if (!pm) return;
	int32_t was = 0;
	if (!WritePartyManagerCrossplay(pm, &was)) return;
	if (was != 1 && !logged)
	{
		logged = true;
		Say("CROSSPLAY cached value at PartyManager+0xB44 was " + std::to_string(was) +
			" - set to 1 (Restricted Matches read this)");
	}
}

// THE ACTUAL RESTRICTED-MATCHES GATE (live script dump, 2026-10-21).
//
// WBP_Sheik_Social_Settings_C::IsCrossplayEnabled (175 bytes) is:
//     GetSheikGameInstance -> GetSheikSavedSettings -> [bEnableCrossplay]
//     HasUserPrivilege(CrossPlay) -> BooleanAND -> return
// The privilege comes from the online subsystem's identity interface, and with
// no platform behind the backend it is always false (PRIVPROBE: CrossPlay=no).
// The BP graph calls HasUserPrivilege as a direct native final-function call, so
// it never passes ProcessEvent and no PE override can see it. Answer it at the
// native UFunction's Func pointer instead: type == CrossPlay(1) -> true, every
// other privilege (Multiplayer/Communications) still goes to the real function.
// Params layout is { ESheikUserPrivilege Type @0; bool ReturnValue @1; }, so the
// result pointer is the return slot and the type sits one byte before it.
using UserPrivilegeFn = void (*)(UObject*, void*, void*);
static UserPrivilegeFn s_OrigHasUserPrivilege = nullptr;
static UFunction* s_HasUserPrivilegeFn = nullptr;
static bool s_HasUserPrivilegePatched = false;

static void __fastcall HasUserPrivilegeStub(UObject* ctx, void* stack, void* result)
{
	// Two callers, two shapes: ProcessEvent passes Params+ReturnValueOffset as
	// Result; the Blueprint VM's native-call path can pass NULL and keep the
	// params in the FFrame locals buffer (FFrame::Locals is at +0x18 here).
	uint8_t* params = result ? static_cast<uint8_t*>(result) - 1 : nullptr;
	// Blueprint path: FFrame, not ProcessEvent. The old code looked for Node at +0x00 and
	// Locals at +0x18, which is not this build's layout - so every Blueprint call fell
	// through to the platform's "no" while our own ProcessEvent probes read "yes". That
	// mismatch is what kept the Restricted Matches buttons refusing with the crossplay
	// popup even though the setting was on. UE4's FFrame is
	// Node / Object / Code / Locals at 8-byte steps, so find Node by identity and take
	// Locals three slots later rather than hardcoding an offset that may shift again.
	if (!params && stack && s_HasUserPrivilegeFn)
	{
		auto* slots = reinterpret_cast<uint8_t**>(stack);
		for (int i = 0; i < 8; ++i)
		{
			if (reinterpret_cast<UObject*>(slots[i]) != s_HasUserPrivilegeFn) continue;
			params = slots[i + 3];        // Node -> Object -> Code -> Locals
			break;
		}
	}
	if (params && params[0] == 1 /* ESheikUserPrivilege::CrossPlay */)
	{
		params[1] = 1;
		if (result) *static_cast<uint8_t*>(result) = 1;
		static int s_calls = 0;
		if (s_calls < 6)
		{
			++s_calls;
			Say("CROSSPLAY HasUserPrivilege(CrossPlay) -> true (resultPtr=" +
			    std::string(result ? "yes" : "null") + ")");
		}
		return;
	}
	if (s_OrigHasUserPrivilege) s_OrigHasUserPrivilege(ctx, stack, result);
}

static void PatchHasUserPrivilege()
{
	if (s_HasUserPrivilegePatched) return;
	UFunction* fn = UObject::FindObject<UFunction>("Function Sheik.SheikBlueprintStatics.HasUserPrivilege");
	if (!fn) return;
	// Func lives at +0xD8 in this build (verified live, see FUNCPTR dump).
	void** slot = reinterpret_cast<void**>(reinterpret_cast<char*>(fn) + 0xD8);
	if (!*slot || *slot == reinterpret_cast<void*>(&HasUserPrivilegeStub)) return;
	DWORD oldProtect = 0;
	if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect)) return;
	s_HasUserPrivilegeFn = fn;
	s_OrigHasUserPrivilege = reinterpret_cast<UserPrivilegeFn>(*slot);
	*slot = reinterpret_cast<void*>(&HasUserPrivilegeStub);
	VirtualProtect(slot, sizeof(void*), oldProtect, &oldProtect);
	s_HasUserPrivilegePatched = true;
	Say("CROSSPLAY HasUserPrivilege(CrossPlay) answered true at the native Func "
	    "(Restricted Matches gate; other privileges untouched)");
}

// THE Restricted Matches gate (ubergraph dump, 2026-10-22):
//     +0x642 GetSheikGameInstance -> +0x66d GetUITitleStorageInterface
//     -> +0x697 IsFeatureEntitlementEnabled -> +0x6f1 NavigateToScreen
// BOTH Create and Join hang on that single call. (The crossplay call at +0xbbf
// belongs to the Crossplay toggle row, not to these buttons.)
//
// IsFeatureEntitlementEnabled (0x14135C880) walks a table on the interface:
//     base = [this+0x1C0], count = [this+0x1C8], stride 0x20
//     entry: wchar_t* name @+0x08, length @+0x10, bool @+0x18
// and returns that bool, or false when the name is not found. The table is built
// from the title-storage file we serve (FeatureEntitlement/DT_FeatureEntitlements.json,
// bUnlockEntitlementByDefault). Read it out so a name mismatch or a false flag is
// visible instead of guessed, and set the flag - a data write to a game object, the
// same shape as the title-storage retrieval flag fix. No code is modified.
struct FeatEntRow { char name[96]; int enabled; int wasEnabled; };

// SEH leaf (no C++ objects, so __try is allowed): read the table and raise the flags.
// Returns how many rows were read, or -1 on fault.
static int ReadFeatureEntitlementRowsLeaf(void* tsObj, FeatEntRow* out, int cap)
{
	__try
	{
		auto* self = static_cast<uint8_t*>(tsObj);
		auto* base = *reinterpret_cast<uint8_t**>(self + 0x1C0);
		const int count = *reinterpret_cast<int*>(self + 0x1C8);
		if (!base || count <= 0 || count > 256) return 0;
		int n = 0;
		for (int i = 0; i < count && n < cap; ++i)
		{
			uint8_t* e = base + (size_t)i * 0x20;
			const wchar_t* w = *reinterpret_cast<wchar_t**>(e + 0x08);
			const int len = *reinterpret_cast<int*>(e + 0x10);
			uint8_t* flag = e + 0x18;
			out[n].name[0] = 0;
			if (w && len > 0 && len < 90)
			{
				int k = 0;
				for (; k + 1 < len; ++k) out[n].name[k] = (w[k] < 128) ? (char)w[k] : '?';
				out[n].name[k] = 0;
			}
			out[n].wasEnabled = *flag;
			if (*flag != 1) *flag = 1;
			out[n].enabled = *flag;
			++n;
		}
		return n;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static void TickFeatureEntitlementTable(const ULONGLONG now)
{
	static ULONGLONG next = 0;
	static bool dumped = false;
	if (now < next) return;
	next = now + 3000;
	USheikUITitleStorageInterface* ts = nullptr;
	for (USheikUITitleStorageInterface* c : UObject::FindObjects<USheikUITitleStorageInterface>())
	{
		if (!c) continue;
		if (std::string(c->GetFullName()).find("Default__") != std::string::npos) continue;
		ts = c; break;
	}
	if (!ts) return;
	FeatEntRow rows[64] = {};
	const int n = ReadFeatureEntitlementRowsLeaf(ts, rows, 64);
	if (n <= 0) return;
	for (int i = 0; i < n; ++i)
	{
		if (!dumped)
			Say("FEATENT row[" + std::to_string(i) + "] '" + rows[i].name + "' enabled=" +
				std::to_string(rows[i].wasEnabled));
		else if (rows[i].wasEnabled != 1)
			Say(std::string("FEATENT re-enabled '") + rows[i].name + "'");
	}
	dumped = true;
}

// Dev trigger for the Restricted Matches crossplay gate: drop
// %TEMP%\RVTester\scriptdump.txt (first line = function-name filter, empty = all)
// and every matching WBP_Sheik_Social_Settings_C function is dumped once per file
// write - live Script bytes, resolved native UFunction refs and FName refs.
// The cooked .uasset export blobs cannot be parsed by field offset (this build's
// UStruct layout is shifted), so read the loaded function instead of guessing.
static void TickScriptDump(const ULONGLONG now)
{
	static ULONGLONG next = 0;
	static FILETIME last = {};
	if (now < next) return;
	next = now + 1000;

	wchar_t tmp[MAX_PATH] = {};
	GetTempPathW(MAX_PATH, tmp);
	std::wstring path = std::wstring(tmp) + L"RVTester\\scriptdump.txt";
	WIN32_FILE_ATTRIBUTE_DATA fad = {};
	if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return;
	if (fad.ftLastWriteTime.dwLowDateTime == last.dwLowDateTime &&
	    fad.ftLastWriteTime.dwHighDateTime == last.dwHighDateTime) return;
	last = fad.ftLastWriteTime;

	std::string filter;
	HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
	                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h != INVALID_HANDLE_VALUE)
	{
		char buf[256] = {};
		DWORD got = 0;
		ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
		CloseHandle(h);
		filter.assign(buf, got);
	}

	// The file is "<class substring>" on the first line and an optional "<function substring>"
	// on the second. The class was hardcoded to Social_Settings, which is why the Create
	// button's real owner was never dumped - OpenRestrictedMatchErrorPopup is never called
	// from the Social_Settings ubergraph, so the popup comes from another widget.
	auto trim = [](std::string& s) {
		size_t a = 0;
		while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
		if (a) s.erase(0, a);
		while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
	};
	std::string clsFilter, fnFilter;
	{
		const size_t nl = filter.find('\n');
		clsFilter = (nl == std::string::npos) ? filter : filter.substr(0, nl);
		if (nl != std::string::npos)
		{
			fnFilter = filter.substr(nl + 1);
			const size_t nl2 = fnFilter.find('\n');
			if (nl2 != std::string::npos) fnFilter.resize(nl2);
		}
		trim(clsFilter);
		trim(fnFilter);
		if (clsFilter.empty()) clsFilter = "Social_Settings";
	}

	int n = 0;
	for (UFunction* f : UObject::FindObjects<UFunction>())
	{
		if (!f || !f->Outer) continue;
		if (f->Outer->GetName().find(clsFilter) == std::string::npos) continue;
		const std::string fname = f->GetName();
		if (!fnFilter.empty() && fname.find(fnFilter) == std::string::npos) continue;
		// Func lives at +0xD8 in this build (verified live, see FUNCPTR dump).
		void* func = *reinterpret_cast<void**>(reinterpret_cast<char*>(f) + 0xD8);
		char fb[64];
		snprintf(fb, sizeof(fb), " Func=%p", func);
		Say("SCRIPTDUMP " + fname + fb);
		DumpFunctionScript(f);
		DumpScriptBinary(f);
		++n;
	}
	Say("SCRIPTDUMP done: " + std::to_string(n) + " function(s) class='" + clsFilter +
		"' fn='" + fnFilter + "'");
}

static std::wstring PreferredCustomConfigW(); // defined below (native create/join fallback mode)
static std::string SelectedMatchModeConfig();  // ditto - the Match Mode row the host picked
static void PopulateMatchModeOptions(UObject* details);  // ditto
static UObject* FindLiveByClassPath(const char* classPath);
static UObject* FindLiveByClassNameContains(const char* sub);
static void RefreshRestrictedButtons();      // defined below, with the Restricted Matches helpers
static void RefreshMatchModeOptions();       // ditto
void RememberSocialSettingsWidget(UObject*); // ditto - called from the ProcessEvent hook
void RememberCreationDetailsWidget(UObject*); // ditto


static int32_t LiveMatchModeOptionCount();   // defined below

// The four modes the launcher offers, and the restricted matchmaking config each one names.
static const wchar_t* const kModeLabels[4]  = { L"Solos", L"Duos", L"Trios", L"Squads" };
static const char* const    kModeConfigs[4] = { "battleroyale-solo-restricted",
                                                "battleroyale-duo-restricted",
                                                "battleroyale-trio-restricted",
                                                "battleroyale-quad-restricted" };
static FWeakObjectPtr g_MatchModeToggle{};           // the live row we filled

// See the call site in TickForceCrossplay. The row is refilled whenever the game empties it,
// but a single row instance is never fought forever.
static const void* g_MatchModeRowFilled = nullptr;   // which row the counter below belongs to
static int  g_MatchModeFills = 0;
static const int kMatchModeFills = 40;

// Scanning the global object array is only ever allowed while the Create screen is actually up.
//
// A per-tick scan that ran forever is what crashed the GC thread on travel: FAsyncPurge is
// collecting objects while our scan reads Class->GetName() on them, and the game dies with
// "Runnable thread FAsyncPurge crashed" a few hundred ms after LoadMap. The file already said
// so - "an earlier version scanned the whole object array every 2 s forever ... that was the
// crash" - and a scan with no window put it straight back. Set when the restricted Create
// screen is built or shown, cleared the moment a travel starts.
static ULONGLONG g_MatchModeScanUntil = 0;
static const unsigned long long kMatchModeScanMs = 30000;

// A UFunction on an object's OWN class (or a super), by plain name.
//
// The path-string form - FindObject<UFunction>("Function WBP_X.WBP_X_C.Thing") - does not resolve
// for several of this build's Blueprint classes, so anything looked up that way can silently come
// back null. Walking Children off the live object's class needs no path.
static UFunction* FindFunctionOn(UObject* obj, const char* name)
{
	if (!obj || !name) return nullptr;
	for (UClass* c = obj->Class; c; c = static_cast<UClass*>(c->SuperField))
		for (UField* f = c->Children; f; f = f->Next)
			if (f && f->GetName() == name)
				return static_cast<UFunction*>(f);
	return nullptr;
}

// How many options the LIVE Match Mode row holds, or -1 when the row is not up.
//
// The row is WBP_Sheik_MultiToggle_C named MatchModeToggle, and the live one lives under the
// Transient package - WBP_X.WBP_X_C.WidgetTree.* objects of the same name are the blueprint's own
// TEMPLATES and nothing on screen reads them. Outer chain is walked with GetName() only; building
// full names here walks the chain allocating strings and has raced FAsyncPurge before.
static int32_t LiveMatchModeOptionCount()
{
	for (int32_t i = 0; i < UObject::GetGlobalObjects().Count(); ++i)
	{
		auto* o = UObject::GetGlobalObjects().GetByIndex(i);
		if (!o || !o->Class) continue;
		if (o->Class->GetName().find("MultiToggle") == std::string::npos) continue;
		if (o->GetName() != "MatchModeToggle") continue;
		UObject* root = o; int hops = 0;
		while (root->Outer && hops++ < 16) root = root->Outer;
		if (root->GetName() != "Transient") continue;          // template, not the live row
		return *reinterpret_cast<const int32_t*>(
			reinterpret_cast<const char*>(o) + 0x510 + 8);     // TArray<FText> Options .Num
	}
	return -1;
}

// The LIVE Match Mode row itself, typed, so the widget's own Blueprint calls can be used.
static UWBP_Sheik_MultiToggle_C* LiveMatchModeRow()
{
	for (int32_t i = 0; i < UObject::GetGlobalObjects().Count(); ++i)
	{
		auto* o = UObject::GetGlobalObjects().GetByIndex(i);
		if (!o || !o->Class) continue;
		if (o->Class->GetName().find("MultiToggle") == std::string::npos) continue;
		if (o->GetName() != "MatchModeToggle") continue;
		UObject* root = o; int hops = 0;
		while (root->Outer && hops++ < 16) root = root->Outer;
		if (root->GetName() != "Transient") continue;      // template, not the live row
		return static_cast<UWBP_Sheik_MultiToggle_C*>(o);
	}
	return nullptr;
}

// The generated wrappers resolve their UFunction on first use and do NOT check it, so make
// sure the whole set is there before any of them is called.
static bool MultiToggleApiReady()
{
	static int s_ok = -1;
	if (s_ok < 0)
	{
		static const char* const kNeeded[] = {
			"Function WBP_Sheik_MultiToggle.WBP_Sheik_MultiToggle_C.RemoveAllOptions",
			"Function WBP_Sheik_MultiToggle.WBP_Sheik_MultiToggle_C.AddOption",
			"Function WBP_Sheik_MultiToggle.WBP_Sheik_MultiToggle_C.SetCurrentOptionByIndex",
			"Function WBP_Sheik_MultiToggle.WBP_Sheik_MultiToggle_C.ForceCurrentOptionUpdate",
			"Function WBP_Sheik_MultiToggle.WBP_Sheik_MultiToggle_C.SetDisabled",
			"Function WBP_Sheik_MultiToggle.WBP_Sheik_MultiToggle_C.UpdateArrowsDisabled",
		};
		s_ok = 1;
		for (const char* n : kNeeded)
			if (!UObject::FindObject<UFunction>(n)) { s_ok = 0; break; }
		if (!s_ok) Say("CUSTOMMATCH: the MultiToggle Blueprint calls did not resolve");
	}
	return s_ok == 1;
}

// Put the launcher's four modes on the row, through the widget's OWN typed calls - the same
// sequence the Servers tab uses for the rows it builds, which is why those rows work:
//   RemoveAllOptions -> AddOption per mode -> SetCurrentOptionByIndex -> ForceCurrentOptionUpdate
// followed by waking the row and its two arrows, because a row the game left disabled shows
// its options but will not scroll.
//
// We do NOT ask the game's SetupMatchConfigOptions to run again. Its filter comes out empty on
// the backend, and it begins with Array_Clear - so re-running it is exactly what wiped a list we
// had just put in. Returns how many options the row holds afterwards, or -1 if it could not act.
static int FillMatchModeRow()
{
	// EXPERIMENT (2026-10-26): RVCUSTOMMATCH_NOFILL=1 leaves the Match Mode row alone.
	//
	// The custom-match crash is a use-after-free: FAsyncPurge reads an object whose first
	// 8 bytes are always 0x00000001E3190660 - which is FMallocBinned2's FFreeBlock header
	// (BlockSize 0x660, PoolIndex 25, Canary 0xE3, NumFreeBlocks 1) - across 10 crashes,
	// 3 exe bases and 10 object addresses. So a 1361..1632-byte object was freed while still
	// queued for destruction. UWBP_Sheik_MultiToggle_C is 1464 bytes, in that bin, and every
	// crash followed this fill; the launcher create, which never fills it, does not crash.
	// The takeover falls back to Solos when the config is empty, so a create still works.
	static const bool s_noFill = GetEnvironmentVariableW(L"RVCUSTOMMATCH_NOFILL", nullptr, 0) > 0;
	if (s_noFill) return -1;
	if (!MultiToggleApiReady()) return -1;
	UWBP_Sheik_MultiToggle_C* row = LiveMatchModeRow();
	if (!row) return -1;

	// FText has no layout worth building by hand - let the engine make one from a string.
	UKismetTextLibrary* textLib = UObject::FindObject<UKismetTextLibrary>();
	if (!textLib) { Say("CUSTOMMATCH: no KismetTextLibrary - cannot name the modes"); return -1; }

	row->RemoveAllOptions(true);
	for (int i = 0; i < 4; ++i)
		row->AddOption(textLib->Conv_StringToText(FString(kModeLabels[i])), false);
	row->SetCurrentOptionByIndex(0, false);
	row->ForceCurrentOptionUpdate(false);

	row->SetDisabled(false);
	if (row->ArrowLeftButton)
	{
		row->ArrowLeftButton->SetIsEnabled(true);
		row->ArrowLeftButton->SetRenderOpacity(1.0f);
	}
	if (row->ArrowRightButton)
	{
		row->ArrowRightButton->SetIsEnabled(true);
		row->ArrowRightButton->SetRenderOpacity(1.0f);
	}
	row->UpdateArrowsDisabled();

	g_MatchModeToggle.Set(row);
	return row->Options.Count();
}

// Keep the row populated for as long as the Create screen is up. Cheap: it only looks at the
// option count, and only acts when that count is zero, so a row that is already good is never
// touched. Skipped entirely during a world travel - calling into live widgets then has raced
// FAsyncPurge before.
static void TickMatchModeRow()
{
	if (!TicksAreQuiet()) return;
	// Outside the Create screen there is nothing to fill, so nothing is looked at either.
	if (GetTickCount64() >= g_MatchModeScanUntil) return;

	const int32_t have = LiveMatchModeOptionCount();
	if (have < 0)   // the Create screen is not up; forget the row we were tracking
	{
		g_MatchModeRowFilled = nullptr;
		g_MatchModeFills = 0;
		return;
	}
	if (have > 0) return;   // populated already - leave it alone

	UWBP_Sheik_MultiToggle_C* row = LiveMatchModeRow();
	if (!row) return;
	if (static_cast<const void*>(row) != g_MatchModeRowFilled)
	{
		g_MatchModeRowFilled = static_cast<const void*>(row);
		g_MatchModeFills = 0;
	}
	if (g_MatchModeFills >= kMatchModeFills) return;
	++g_MatchModeFills;

	const int filled = FillMatchModeRow();
	if (g_MatchModeFills <= 3 || (g_MatchModeFills % 10) == 0)
		Say("CUSTOMMATCH: put the launcher's modes on the Match Mode row (fill " +
			std::to_string(g_MatchModeFills) + ", row now holds " + std::to_string(filled) +
			" option(s))");
}

static void TickForceCrossplay(const ULONGLONG now)
{
	static ULONGLONG next = 0;
	static bool loggedOnce = false;
	if (now < next) return;
	next = now + 2000;
	TickCachedCrossplay(now);
	TickFeatureEntitlementTable(now);   // the real Restricted Matches gate
	PatchHasUserPrivilege();
	ProbeUserPrivilegesOnce();
	ProbeRestrictedMatchOnce(now);
	ProbeDirectTravelOnce(now);
	// The Match Mode row is no longer filled by us: the Create screen re-fetches the config list
	// itself as it activates (see the RestrictedMatchCreationDetails block in PatchProcessEvent),
	// so the game builds its own row.

	// RefreshRestrictedButtons / RefreshMatchModeOptions removed 2026-10-22. Both re-ran the
	// widget's own UI functions every 2 s on the LIVE Create screen, and SetupMatchConfigOptions
	// rebuilds the option arrays each call - the game then crashed in FAsyncPurge (GC) a few
	// seconds after a create. They were workarounds for the button gates, which are now fixed
	// properly (the RestrictedMatchEntitlement name + the CrossPlay privilege), so nothing is
	// lost by dropping them. Do not reintroduce per-tick calls into live widget functions.
	auto* gi = FindLiveObject<USheikGameInstance>();
	if (!gi) return;
	unsigned prev = 0xFF;
	const int r = ForceCrossplaySettingLeaf(gi, &prev);
	if (r == 0 || !loggedOnce)
	{
		loggedOnce = true;
		Say("crossplay force: prev=" + std::to_string(prev) + " result=" + std::to_string(r) +
			" (0=flipped 1=already 2=nosettings 3=fault)");
	}
}

// Game thread: answer a parked RESTRICTED unlock request. Logs the wallet id the
// create screen looks for, then calls the game's own debug unlock so the
// "RestrictedMatchCreation" entitlement lands in the live wallet.
static void TickRestrictedUnlock()
{
	if (InterlockedCompareExchange(&g_UnlockRestrictedPending, 0, 1) != 1) return;
	auto* gi = FindLiveObject<USheikGameInstance>();
	if (!gi)
	{
		InterlockedExchange(&g_UnlockRestrictedPending, 1);   // try next tick
		return;
	}
	if (UFunction* fnWallet = UObject::FindObject<UFunction>(
			"Function Sheik.SheikGameInstance.GetRestrictedMatchWalletId"))
	{
		USheikGameInstance_GetRestrictedMatchWalletId_Params p{};
		if (GuardedProcessEvent(gi, fnWallet, &p))
			Say("RESTRICTED wallet id='" + p.ReturnValue.GetName() + "'");
	}
	UFunction* fnUnlock = UObject::FindObject<UFunction>(
		"Function Sheik.SheikGameInstance.TestUnlockRestrictedMatchCreationEntitlement");
	if (!fnUnlock)
	{
		Say("RESTRICTED unlock function not present on this build");
		return;
	}
	USheikGameInstance_TestUnlockRestrictedMatchCreationEntitlement_Params p{};
	const bool called = GuardedProcessEvent(gi, fnUnlock, &p);
	Say(std::string("RESTRICTED TestUnlockRestrictedMatchCreationEntitlement -> ") +
	    (called ? "called" : "NO"));
}

// HasUserPrivilege (0x1413D1520) answers from a cache, not the network: it resolves the SHEIK
// subsystem, then its identity interface, and looks the privilege bit up in a TMap<int32,bool>
// at [identity+0xE8] + 0x2F0 (keys 1 Multiplayer, 2 Communications, 4 CrossPlay; a miss reads
// false). This walks that map so we can tell "key present and false" from "key never set".
// SEH leaf - no C++ objects in here, the caller formats the result.
struct PrivEntry { int32_t key; uint8_t val; };
struct PrivMapInfo { void* ss; void* ident; void* owner; void* data; int num; int freeNum; };
static int ReadPrivilegeMapLeaf(PrivEntry* out, int maxOut, int* outCount, PrivMapInfo* info)
{
	__try
	{
		auto* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
		using FnGetSubsys = void*(*)(void*, const wchar_t*, int);
		using FnGetIdent  = void*(*)(void*);
		unsigned char tmp[128] = {};
		void* ss = reinterpret_cast<FnGetSubsys>(exe + 0x165fe50)(tmp, L"SHEIK", 1);
		info->ss = ss;
		if (!ss) return 1;
		void* ident = reinterpret_cast<FnGetIdent>(exe + 0xad1ec0)(ss);
		info->ident = ident;
		if (!ident) return 2;
		char* O = *reinterpret_cast<char**>(reinterpret_cast<char*>(ident) + 0xE8);
		info->owner = O;
		if (!O) return 3;
		char* data = *reinterpret_cast<char**>(O + 0x2F0);
		const int num = *reinterpret_cast<int*>(O + 0x2F8);
		info->data = data;
		info->num = num;
		info->freeNum = *reinterpret_cast<int*>(O + 0x324);
		if (!data || num < 0 || num > 4096) return 4;
		int n = 0;
		for (int i = 0; i < num && n < maxOut; ++i)
		{
			out[n].key = *reinterpret_cast<int*>(data + 16 * i);
			out[n].val = *reinterpret_cast<unsigned char*>(data + 16 * i + 4);
			++n;
		}
		*outCount = n;
		return 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return 9; }
}

// The Settings > Social Create / Join buttons run IsCrossplayEnabled before they open anything,
// and that check is an intra-Blueprint call - it never reaches ProcessEvent, so it cannot be
// answered the way the party gates are. Its inputs are a platform privilege the backend has no
// way to set (GATEPROBE: Multiplayer=no), so the buttons refuse even though every other gate
// passes (wallet owned, in frontend, not matchmaking, crossplay setting on).
//
// The button's own bound event DOES come through ProcessEvent, so open the game's own screen
// from there instead. The player gets the native code entry on
// WBP_Sheik_Screen{Start,Join}RestrictedMatch, and the confirm handler below picks the code up.
// Nothing is patched: this is one ProcessEvent call on the game's own navigation function.
// Some classes we need live in packages this project does not link a StaticClass() for, so
// resolve the class by path and take the running instance (never the class default object).
static UObject* FindLiveByClassPath(const char* classPath)
{
	UClass* cls = UObject::FindClass(classPath);
	if (!cls) return nullptr;
	for (int32_t i = 0; i < UObject::GetGlobalObjects().Count(); ++i)
	{
		auto* o = UObject::GetGlobalObjects().GetByIndex(i);
		if (!o || !o->IsA(cls)) continue;
		if (o->GetFullName().find("Default__") != std::string::npos) continue;
		return o;
	}
	return nullptr;
}

// The gate popup is created by the button's own graph, which runs to completion before this
// hook sees the event - so it is already on screen by the time we navigate. Clear it.
static void CloseGatePopups()
{
	UObject* ps = FindLiveByClassPath("Class Sheik.SheikPopupSystem");
	UFunction* fn = UObject::FindObject<UFunction>("Function Sheik.SheikPopupSystem.CloseAllPopups");
	if (ps && fn) GuardedProcessEvent(ps, fn, nullptr);
}

// "Create a Match" stays unclickable because UpdateRestrictedMatchmakingCreation ran once while
// the wallet was still loading and called SetCanBeNavigatedTo(false); nothing re-runs it when the
// entitlements land, so the button never fires its bound event (measured: the Create press
// produces a popup with no BndEvt at all, while Join's BndEvt does arrive). Both updates are
// ordinary UFunctions on the widget, so re-running them re-reads today's values - the wallet now
// reports the RestrictedMatchCreation asset as owned - and re-enables the button. Idempotent:
// this is exactly what the widget calls itself.
// Which restricted config a native create/join should use when the in-game Match Mode list is
// empty. Defaults to Solos; the launcher's Custom Match page overrides it whenever the host
// picks a mode there, so the two ways in agree.
static SRWLOCK g_PreferredCfgLock = SRWLOCK_INIT;
static std::wstring g_PreferredCustomConfig = L"battleroyale-solo-restricted";
void RVSetPreferredCustomConfig(const std::string& cfg)
{
	if (cfg.empty()) return;
	AcquireSRWLockExclusive(&g_PreferredCfgLock);
	g_PreferredCustomConfig.assign(cfg.begin(), cfg.end());
	ReleaseSRWLockExclusive(&g_PreferredCfgLock);
}
static std::wstring PreferredCustomConfigW()
{
	AcquireSRWLockShared(&g_PreferredCfgLock);
	std::wstring v = g_PreferredCustomConfig;
	ReleaseSRWLockShared(&g_PreferredCfgLock);
	return v;
}

static volatile LONG g_InRestrictedRefresh = 0;
static FWeakObjectPtr g_SocialSettingsWidget{};
void RememberSocialSettingsWidget(UObject* w) { if (w) g_SocialSettingsWidget.Set(w); }

static FWeakObjectPtr g_CreationDetailsWidget{};
void RememberCreationDetailsWidget(UObject* w) { if (w) g_CreationDetailsWidget.Set(w); }

// Re-run the Match Mode builder on the live Create-screen widget. Idempotent - it is the
// widget's own function, and it rebuilds the option list from today's config list.
static void RefreshMatchModeOptions()
{
	UObject* w = g_CreationDetailsWidget.Get();
	if (!w) return;
	UFunction* fn = UObject::FindObject<UFunction>(
		"Function WBP_Sheik_RestrictedMatchCreationDetails."
		"WBP_Sheik_RestrictedMatchCreationDetails_C.SetupMatchConfigOptions");
	if (!fn) return;
	const auto* fraw = reinterpret_cast<const unsigned char*>(fn);
	const uint16_t parmsSize = *reinterpret_cast<const uint16_t*>(fraw + 0xB6);
	if (parmsSize > 256) return;
	unsigned char parms[256] = {};
	const bool ok = GuardedProcessEvent(w, fn, parms);
	static ULONGLONG s_log = 0;
	const ULONGLONG now = GetTickCount64();
	if (now >= s_log)
	{
		s_log = now + 15000;
		Say(std::string("CUSTOMMATCH: re-ran SetupMatchConfigOptions -> ") +
			(ok ? "called" : "FAILED") + " (parms=" + std::to_string(parmsSize) + ")");
	}
}

static void RefreshRestrictedButtons()
{
	if (InterlockedCompareExchange(&g_InRestrictedRefresh, 1, 0) != 0) return;   // no re-entry
	UObject* w = g_SocialSettingsWidget.Get();
	if (w)
	{
		static const char* const kFns[] = {
			"Function WBP_Sheik_Social_Settings.WBP_Sheik_Social_Settings_C.UpdateRestrictedMatchmakingCreation",
			"Function WBP_Sheik_Social_Settings.WBP_Sheik_Social_Settings_C.UpdateRestrictedMatchmakingButtons",
			"Function WBP_Sheik_Social_Settings.WBP_Sheik_Social_Settings_C.UpdateCopyRestrictedMatchCodeButton",
			// SetupCrossplayControls greys the Crossplay row whenever HasUserPrivilege reads
			// false, so the player cannot drive the game's own crossplay path at all. This is
			// the widget's own un-grey function - calling it just restores the row.
			"Function WBP_Sheik_Social_Settings.WBP_Sheik_Social_Settings_C.EnableCrossplayToggle",
		};
		for (const char* path : kFns)
			if (UFunction* f = UObject::FindObject<UFunction>(path))
			{
				unsigned char parms[64] = {};
				GuardedProcessEvent(w, f, parms);
			}
		// Re-running the updates is not enough: the Create button stays unclickable (measured -
		// its bound event never fires, while Join's does), even though every input the widget
		// consults now reads green (GATEPROBE: wallet owned, ShouldDisable* false,
		// CheckIfPartiedButNotLeader false, IsCrossplayEnabled true). So set the flag on the two
		// buttons directly, with the game's own setter. Offsets from
		// WBP_Sheik_Social_Settings_Classes.h: RestrictedMatchCreate 0x500, RestrictedMatchJoin 0x508.
		if (UFunction* fnNav = UObject::FindObject<UFunction>(
				"Function IGUserInterface.IGUI_WidgetBase.SetCanBeNavigatedTo"))
		{
			static ULONGLONG s_btnLog = 0;
			const ULONGLONG now2 = GetTickCount64();
			const bool logNow = now2 >= s_btnLog;
			if (logNow) s_btnLog = now2 + 30000;
			static const struct { uint32_t off; const char* name; } kButtons[] = {
				{ 0x500, "RestrictedMatchCreate" }, { 0x508, "RestrictedMatchJoin" }
			};
			// A settings button carries its OWN disabled flag - UWBP_Sheik_SettingsButton_C
			// IsDisabled at 0x4E8, driven by SetDisabled(bool). That, not navigability, is what
			// swallows the Create press: with SetCanBeNavigatedTo(true) alone the button still
			// never fired its bound event. Clear both.
			UFunction* fnDis = UObject::FindObject<UFunction>(
				"Function WBP_Sheik_SettingsButton.WBP_Sheik_SettingsButton_C.SetDisabled");
			for (const auto& b : kButtons)
			{
				auto* btn = *reinterpret_cast<UObject**>(reinterpret_cast<char*>(w) + b.off);
				if (!btn) { if (logNow) Say(std::string("CUSTOMMATCH: ") + b.name + " button is null"); continue; }
				const bool wasDisabled = *(reinterpret_cast<unsigned char*>(btn) + 0x4E8) != 0;
				unsigned char on[8] = { 1 };
				GuardedProcessEvent(btn, fnNav, on);
				bool clearedDisabled = false;
				if (fnDis)
				{
					unsigned char off[8] = { 0 };   // SetDisabled(false)
					clearedDisabled = GuardedProcessEvent(btn, fnDis, off);
				}
				if (logNow) Say(std::string("CUSTOMMATCH: ") + b.name + " IsDisabled was " +
					(wasDisabled ? "TRUE" : "false") + "; SetDisabled(false) -> " +
					(clearedDisabled ? "called" : fnDis ? "FAILED" : "no function") +
					"; now " + (*(reinterpret_cast<unsigned char*>(btn) + 0x4E8) ? "TRUE" : "false"));
			}
		}
		static ULONGLONG s_log = 0;
		const ULONGLONG now = GetTickCount64();
		if (now >= s_log) { s_log = now + 30000; Say("CUSTOMMATCH: re-ran the Restricted Matches button updates"); }
	}
	else
	{
		static ULONGLONG s_noLog = 0;
		const ULONGLONG now = GetTickCount64();
		if (now >= s_noLog) { s_noLog = now + 30000; Say("CUSTOMMATCH: Social Settings widget not seen yet"); }
	}
	InterlockedExchange(&g_InRestrictedRefresh, 0);
}


// ---------------------------------------------------------------------------
// Match Mode on the in-game Create Restricted Match screen.
//
// The game builds that list itself in SetupMatchConfigOptions, and on the backend it comes out
// empty ("No Options") - which left MatchConfig blank and made every native create die with
// "Matchmaking Failed". Rather than keep guessing at its filter, fill the selector with the same
// four modes the launcher offers, using the widget's own AddOption, and remember which one the
// host picked so the confirm can name the matching restricted config.
//
// Done ONCE per screen activation, never per tick: re-running the widget's own list builders on
// a live widget crashed the game in FAsyncPurge.
// ---------------------------------------------------------------------------
static const void* g_MatchModeFilledFor = nullptr;   // one fill per widget instance

// Called when the Create screen is constructed/activated: fill the row straight away rather
// than waiting for the next 2 s tick, so it is already populated when the player looks at it.
static void PopulateMatchModeOptions(UObject* details)
{
	if (!details || details == g_MatchModeFilledFor) return;   // once per widget instance
	const int have = FillMatchModeRow();
	if (have < 0) return;            // no live row yet - the tick will get it
	g_MatchModeFilledFor = details;
	g_MatchModeRowFilled = nullptr;  // the tick re-counts from scratch for this screen
	g_MatchModeFills = 0;
	Say("CUSTOMMATCH: Match Mode row built on screen open, holds " +
		std::to_string(have) + " option(s)");
}

// Which mode the host has selected on that row, as a restricted config name.
static std::string SelectedMatchModeConfig()
{
	UObject* t = g_MatchModeToggle.Get();
	if (!t) return std::string();
	const int32_t idx = *reinterpret_cast<const int32_t*>(
		reinterpret_cast<const char*>(t) + 0x538);          // CurrentOptionIndex
	if (idx < 0 || idx > 3) return std::string();
	return kModeConfigs[idx];
}

static void NavigateToRestrictedScreen(const wchar_t* asset, const char* what)
{
	static ULONGLONG s_last = 0;
	const ULONGLONG now = GetTickCount64();
	if (now - s_last < 1500) return;   // a press can report more than once; open one screen
	s_last = now;

	UFunction* fn = UObject::FindObject<UFunction>(
		"Function IGUserInterface.IGUI_HUDBase.IGUI_NavigateToScreen");
	UObject* hud = FindLiveByClassPath("Class IGUserInterface.IGUI_HUDBase");
	if (!fn || !hud)
	{
		Say(std::string("CUSTOMMATCH ") + what + ": cannot open screen (" +
			(fn ? "no HUD" : "no NavigateToScreen") + ")");
		return;
	}
	unsigned char parms[16] = {};   // FString ScreenAssetName
	if (!SetEngineFString(parms, asset, static_cast<int32_t>(wcslen(asset)) + 1))
	{
		Say(std::string("CUSTOMMATCH ") + what + ": could not build the screen name");
		return;
	}
	CloseGatePopups();   // the refusal popup is already up; it would sit over the screen
	const bool ok = GuardedProcessEvent(hud, fn, parms);
	Say(std::string("CUSTOMMATCH ") + what + ": opened the game's own screen -> " +
		(ok ? "called" : "FAILED"));
}

// Answer a parked GATEPROBE: read every input the Restricted Matches buttons decide on and
// log them together, so one click names the gate that is wrong. See RVRequestGateProbe.
static std::string HexOf(int v)
{
	char b[16];
	snprintf(b, sizeof(b), "%x", v);
	return b;
}

static void TickGateProbe()
{
	if (InterlockedCompareExchange(&g_GateProbePending, 0, 1) != 1) return;
	auto say = [](const std::string& s) { Say("GATEPROBE " + s); };

	auto* gi = FindLiveObject<USheikGameInstance>();
	if (!gi) { InterlockedExchange(&g_GateProbePending, 1); return; }   // try next tick

	// The three platform privileges IsCrossplayEnabled AND-s against the saved setting.
	USheikBlueprintStatics* bps = nullptr;
	for (USheikBlueprintStatics* b : UObject::FindObjects<USheikBlueprintStatics>())
		if (b) { bps = b; break; }
	if (UFunction* fnPriv = UObject::FindObject<UFunction>(
			"Function Sheik.SheikBlueprintStatics.HasUserPrivilege"))
	{
		if (!bps) say("privileges: no BlueprintStatics object");
		else
		{
			std::string line = "privileges:";
			static const char* kNames[3] = { " Multiplayer=", " CrossPlay=", " Communications=" };
			for (int p = 0; p <= 2; ++p)
			{
				struct { uint8_t Type; bool R; } sp{};
				sp.Type = static_cast<uint8_t>(p);
				line += kNames[p];
				line += GuardedProcessEvent(bps, fnPriv, &sp) ? (sp.R ? "YES" : "no") : "ERR";
			}
			say(line);
		}
	}
	else say("privileges: HasUserPrivilege missing");

	// The other half of IsCrossplayEnabled.
	if (gi->SheikSavedSettings)
		say(std::string("SavedSettings.bEnableCrossplay=") +
			(gi->SheikSavedSettings->bEnableCrossplay ? "1" : "0"));
	else say("SavedSettings NULL");

	// ShouldDisableRestrictedMatchCreateandJoinButtons = IsInMatchmaking OR IsDemoBuild OR !IsInFrontend.
	auto callBool = [&](const char* path, UObject* on, const char* label) {
		UFunction* fn = UObject::FindObject<UFunction>(path);
		if (!fn || !on) { say(std::string(label) + "=<missing>"); return; }
		struct { bool R; } p{};
		say(std::string(label) + "=" + (GuardedProcessEvent(on, fn, &p) ? (p.R ? "1" : "0") : "ERR"));
	};
	callBool("Function Sheik.SheikGameInstance.IsInFrontend", gi, "IsInFrontend");
	callBool("Function Sheik.SheikGameInstance.GetIsDemoBuild", gi, "GetIsDemoBuild");
	if (auto* mm = LiveMatchmakingCallbacks())
		callBool("Function Sheik.SheikMatchmakingCallbacks.IsInMatchmaking", mm, "IsInMatchmaking");
	else say("IsInMatchmaking=<no live callbacks>");

	// The create button's own gate: IsWalletAssetUnlocked(GetRestrictedMatchWalletId()).
	USheikGameInstance_GetRestrictedMatchWalletId_Params wid{};
	UFunction* fnWid = UObject::FindObject<UFunction>(
		"Function Sheik.SheikGameInstance.GetRestrictedMatchWalletId");
	const bool gotId = fnWid && GuardedProcessEvent(gi, fnWid, &wid);
	say(std::string("RestrictedMatchWalletId=") + (gotId ? wid.ReturnValue.GetName() : "<ERR>"));

	auto* store = FindLiveObject<USheikStoreSystem>();
	USheikWalletSystem* wallet = nullptr;
	if (store)
	{
		UFunction* fnGet = UObject::FindObject<UFunction>(
			"Function Sheik.SheikStoreSystem.GetWalletSystem");
		USheikStoreSystem_GetWalletSystem_Params wp{};
		if (fnGet && GuardedProcessEvent(store, fnGet, &wp)) wallet = wp.ReturnValue;
	}
	if (!wallet) say("WalletSystem=<null>  (store=" + std::string(store ? "ok" : "null") + ")");
	else if (gotId)
	{
		UFunction* fnUnl = UObject::FindObject<UFunction>(
			"Function Sheik.SheikWalletSystem.IsWalletAssetUnlocked");
		USheikWalletSystem_IsWalletAssetUnlocked_Params up{};
		up.InWalletId = wid.ReturnValue;
		say(std::string("IsWalletAssetUnlocked=") +
			(fnUnl && GuardedProcessEvent(wallet, fnUnl, &up) ? (up.ReturnValue ? "YES" : "no") : "ERR"));
	}

	// The privilege cache itself: which keys the platform actually set.
	PrivEntry ents[64] = {};
	int count = 0;
	PrivMapInfo info{};
	const int rc = ReadPrivilegeMapLeaf(ents, 64, &count, &info);
	{
		char hex[256];
		snprintf(hex, sizeof(hex), "privilege map raw: rc=%d ss=%p ident=%p owner=%p data=%p num=%d free=%d",
			rc, info.ss, info.ident, info.owner, info.data, info.num, info.freeNum);
		say(hex);
	}
	// THE Create gate. The Settings ubergraph runs IsFeatureEntitlementEnabled at +0x697 and
	// raises OpenRestrictedMatchErrorPopup at +0x773 ("your account does not have permission")
	// when it says no. It is a NATIVE UFunction called from Blueprint, so it never passes
	// through ProcessEvent and the widget trace cannot see it - but we can call it ourselves.
	{
		UFunction* fnTs = UObject::FindObject<UFunction>(
			"Function Sheik.SheikGameInstance.GetUITitleStorageInterface");
		USheikGameInstance_GetUITitleStorageInterface_Params tp{};
		UObject* ts = (fnTs && GuardedProcessEvent(gi, fnTs, &tp))
			? reinterpret_cast<UObject*>(tp.ReturnValue) : nullptr;
		UFunction* fnFe = UObject::FindObject<UFunction>(
			"Function Sheik.SheikUITitleStorageInterface.IsFeatureEntitlementEnabled");
		if (!ts || !fnFe) say(std::string("IsFeatureEntitlementEnabled: ") +
			(ts ? "function missing" : "no title storage interface"));
		else
		{
			// Try the name our DT row carries and the two other spellings it could be keyed by.
			static const wchar_t* const kNames[] = {
				L"RestrictedMatchEntitlement", L"RestrictedMatchCreation"
			};
			for (const wchar_t* nm : kNames)
			{
				USheikUITitleStorageInterface_IsFeatureEntitlementEnabled_Params fp{};
				if (!SetEngineFString(&fp.FeatureEntitlementName, nm,
				                      static_cast<int32_t>(wcslen(nm)) + 1)) continue;
				const bool ok = GuardedProcessEvent(ts, fnFe, &fp);
				std::wstring w(nm);
				say("IsFeatureEntitlementEnabled('" + std::string(w.begin(), w.end()) + "')=" +
					(ok ? (fp.ReturnValue ? "YES" : "no") : "ERR"));
			}
		}
	}

	// The Create gate passes when WE call it, so the widget must be asking about a different
	// feature name. Read the literal the ubergraph actually pushes at +0x697.
	if (UFunction* ug = UObject::FindObject<UFunction>(
			"Function WBP_Sheik_Social_Settings.WBP_Sheik_Social_Settings_C.ExecuteUbergraph_WBP_Sheik_Social_Settings"))
	{
		auto* st = reinterpret_cast<UStruct*>(ug);
		const uint8_t* d = st->Script._data;
		const int len = st->Script._count;
		if (d && len > 0x6a0)
		{
			// Any string constant in the window before the call: EX_StringConst (0x1F, ASCII)
			// or EX_UnicodeStringConst (0x20, UTF-16).
			for (int i = 0x600; i < 0x6a0 && i < len; ++i)
			{
				if (d[i] == 0x1F)
				{
					std::string lit;
					int j = i + 1;
					while (j < len && d[j] && lit.size() < 64) lit += static_cast<char>(d[j++]);
					if (lit.size() >= 4) say("ubergraph +0x" + HexOf(i) + " ascii literal '" + lit + "'");
				}
				else if (d[i] == 0x20)
				{
					std::string lit;
					int j = i + 1;
					while (j + 1 < len && (d[j] || d[j + 1]) && lit.size() < 64)
					{ lit += static_cast<char>(d[j]); j += 2; }
					if (lit.size() >= 4) say("ubergraph +0x" + HexOf(i) + " utf16 literal '" + lit + "'");
				}
			}
		}
		else say("ubergraph: script too short to read +0x697 (len=" + std::to_string(len) + ")");
	}

	// The Create screen's Match Mode list is built by SetupMatchConfigOptions:
	//     add = ShouldAddOption(cfg.<memberA>, name) AND cfg.<memberB>
	// Both operands are struct-member reads (EX_StructMemberContext, opcode 0x42), so the
	// property pointer is in the bytecode. Resolve the two and print their names - that says
	// which config field the screen wants and we are not filling.
	if (UFunction* setup = UObject::FindObject<UFunction>(
			"Function WBP_Sheik_RestrictedMatchCreationDetails."
			"WBP_Sheik_RestrictedMatchCreationDetails_C.SetupMatchConfigOptions"))
	{
		auto* st = reinterpret_cast<UStruct*>(setup);
		const uint8_t* d = st->Script._data;
		const int len = st->Script._count;
		int shown = 0;
		for (int i = 0; i + 9 < len && shown < 12; ++i)
		{
			if (d[i] != 0x42) continue;           // EX_StructMemberContext
			auto* prop = *reinterpret_cast<UObject* const*>(d + i + 1);
			if (!prop) continue;
			const std::string nm = prop->GetName();
			if (nm.empty() || nm.size() > 48) continue;
			say("SetupMatchConfigOptions +0x" + HexOf(i) + " reads config member '" + nm + "'");
			++shown;
		}
		if (!shown) say("SetupMatchConfigOptions: no struct-member reads resolved");
	}
	else say("SetupMatchConfigOptions: widget class not loaded (open Create a Match once)");

	// Ask the WIDGET its own verdict rather than rebuilding it from the leaves: these are the
	// exact functions UpdateRestrictedMatchmakingCreation consults before SetCanBeNavigatedTo.
	// They are intra-Blueprint (LOCALFN) when the widget calls them, but they are still ordinary
	// UFunctions, so we can invoke them and read the answer.
	if (UObject* w = g_SocialSettingsWidget.Get())
	{
		static const char* const kAsk[] = {
			"Function WBP_Sheik_Social_Settings.WBP_Sheik_Social_Settings_C.IsCrossplayEnabled",
			"Function WBP_Sheik_Social_Settings.WBP_Sheik_Social_Settings_C.ShouldDisableRestrictedMatchCreateandJoinButtons",
			"Function WBP_Sheik_Social_Settings.WBP_Sheik_Social_Settings_C.ShouldDisableCopyInviteCodeButton",
			"Function WBP_Sheik_Social_Settings.WBP_Sheik_Social_Settings_C.CheckIfPartiedButNotLeader",
		};
		for (const char* path : kAsk)
		{
			UFunction* f = UObject::FindObject<UFunction>(path);
			const char* shortName = strrchr(path, '.');
			shortName = shortName ? shortName + 1 : path;
			if (!f) { say(std::string("widget ") + shortName + "=<missing>"); continue; }
			// ProcessEvent writes ParmsSize bytes - a fixed small buffer smashed the stack and
			// took the whole probe down after the first call. Size the buffer from the function.
			const auto* fraw = reinterpret_cast<const unsigned char*>(f);
			const uint16_t parmsSize = *reinterpret_cast<const uint16_t*>(fraw + 0xB6);
			const uint16_t retOff    = *reinterpret_cast<const uint16_t*>(fraw + 0xB8);
			// ShouldDisable* and friends have no return value (ReturnValueOffset = 0xFFFF):
			// they write their answer to the out-param at offset 0. Read that instead.
			const uint16_t answerAt = (retOff < parmsSize) ? retOff : 0;
			if (parmsSize == 0 || parmsSize > 480)
			{
				say(std::string("widget ") + shortName + "=<odd layout parms=" +
					std::to_string(parmsSize) + " ret=" + std::to_string(retOff) + ">");
				continue;
			}
			unsigned char p[512] = {};
			const bool ok = GuardedProcessEvent(w, f, p);
			say(std::string("widget ") + shortName + "=" +
				(ok ? (p[answerAt] ? "TRUE" : "false") : "ERR") +
				" (parms=" + std::to_string(parmsSize) + " at=" + std::to_string(answerAt) + ")");
		}
	}
	else say("widget: not cached yet (open Settings > Social first)");

	// The game ships its own Create/Join screens (USheikStartRestrictedMatchScreen /
	// USheikJoinRestrictedMatchScreen) with the code entry on them. List whatever exists so we
	// know the asset names AIGUI_HUDBase::IGUI_NavigateToScreen wants.
	{
		int shown = 0;
		for (int32_t i = 0; i < UObject::GetGlobalObjects().Count() && shown < 24; ++i)
		{
			auto* o = UObject::GetGlobalObjects().GetByIndex(i);
			if (!o) continue;
			const std::string full = o->GetFullName();
			if (full.find("RestrictedMatch") == std::string::npos) continue;
			say("obj: " + full);
			++shown;
		}
		if (!shown) say("obj: nothing with 'RestrictedMatch' in the object array");
	}

	if (rc != 0) say("privilege map: unreadable (rc=" + std::to_string(rc) + ")");
	else
	{
		std::string line = "privilege map: " + std::to_string(count) + " slot(s)";
		for (int i = 0; i < count; ++i)
			line += "  [" + std::to_string(ents[i].key) + "]=" + std::to_string(ents[i].val);
		say(line);
	}
	say("done");
}

static void TickNativeWallet(const ULONGLONG now)
{
	static FWeakObjectPtr cachedStore{};
	static bool requested = false, completed = false;
	static int entAttempts = 0, unstuck = 0;
	static ULONGLONG next = 0;
	if (now < next) return;
	next = now + 5000;
	auto* store = static_cast<USheikStoreSystem*>(cachedStore.Get());
	if (!store)
	{
		requested = completed = false;
		entAttempts = unstuck = 0;
		store = FindLiveObject<USheikStoreSystem>();
		if (!store) return;
		cachedStore.Set(store);
	}
	// Re-fire the entitlements query until the wallet ready flag lands.
	// Bounded: 12 attempts over ~60s covers backend restarts without
	// spamming /entitlements/query-entitlements forever. The boot query's
	// dead task first has to be evicted from the pending slot or the native
	// launcher early-outs and no query is ever issued.
	if (!IsNativeWalletReady(store) && entAttempts < 12)
	{
		if (unstuck < 12 && EntitlementTaskDeadLeaf(store))
		{
			ClearEntitlementTaskSlot(store);
			++unstuck;
			RVLog::Line("PROFILE", "Cleared dead pending-entitlement slot (" +
				std::to_string(unstuck) + ")");
		}
		if (TryQueueNativeEntitlementsQuery(store))
		{
			++entAttempts;
			RVLog::Line("PROFILE", "Queued native entitlements refresh (attempt " +
				std::to_string(entAttempts) + ")");
		}
	}
	if (completed) return;
	ESheikStoreErrorType error = ESheikStoreErrorType::QueryFailed;
	const int32_t amount = store->GetVirtualCurrency(&error);
	if (requested && error == ESheikStoreErrorType::Ok)
	{
		completed = true;
		RVLog::Line("PROFILE", "Native wallet query completed; balance=" + std::to_string(amount));
		return;
	}
	if (error == ESheikStoreErrorType::QueryInProgress) return;
	if (TryQueueNativeWalletQuery(store, FindLiveObject<USheikGameInstance>()))
	{
		requested = true;
		RVLog::Line("PROFILE", "Queued native StoreGetVirtualCurrency after authentication");
	}
}

static int g_KickState = 0; // readable from the fault handler

// NOTE (v1.7.31+): the auto-present "open frontend ?closed" travel patch has
// been REMOVED. It was added to force a fresh frontend reload that rebuilt the
// landing page once configs landed, but the travel re-creates the UI widgets
// and the reloaded modal popup system left the input layer stuck consuming all
// events (dead UI). The boot-time rebind stage (state 10) and the input
// watchdog (KillStuckPopupInputConsumption) replace it without traveling.

// The mode card (WBP_Sheik_PlayButton) shows the current mode only when its own setup runs.
// Re-runs SetupPlayButton / SetModeLabel / SetGameModeLabel / UpdateChangeModeButton on every live
// card. True when a card was found.
static bool RefreshModeCard()
{
	const char* kFns[] = { "SetupPlayButton", "SetModeLabel", "SetGameModeLabel", "UpdateChangeModeButton" };
	bool anyCard = false;
	auto& cobjs = UObject::GetGlobalObjects();
	for (int32_t i = 0; i < cobjs.Count(); ++i)
	{
		UObject* o = cobjs.GetByIndex(i);
		if (!o || !o->Class || o->Class->GetName() != "WBP_Sheik_PlayButton_C") continue;
		if (o->GetName().find("Default__") != std::string::npos) continue;
		anyCard = true;
		for (const char* want : kFns)
		{
			UFunction* fn = nullptr;
			for (UStruct* s = o->Class; s && !fn; s = s->SuperField)
				for (UField* c = s->Children; c; c = c->Next)
					if (c->GetName() == want) { fn = static_cast<UFunction*>(c); break; }
			if (!fn) { Say(std::string("cardrefresh: no fn ") + want); continue; }
			if (fn->ParmsSize != 0)
			{
				Say(std::string("cardrefresh: skip ") + want + " (takes " + std::to_string(fn->ParmsSize) + " bytes of params)");
				continue;
			}
			unsigned char params[16] = {};
			const bool ok = GuardedProcessEvent(o, fn, params);
			Say(std::string("cardrefresh: ") + want + (ok ? " ok on " : " FAILED on ") + o->GetName());
		}
	}
	return anyCard;
}

// A custom match leaves the game's current mode on its restricted config (e.g.
// battleroyale-solo-restricted), and the game saves it as the last-played mode. Restricted configs are
// hidden from the mode list, so back at the menu the Play card showed no mode at all until the game
// was restarted. At the menu, not matchmaking and with no custom match in flight, put the regular mode
// back: the last regular mode played if it is still enabled, else Solo, else the first enabled one.
static bool IsRestrictedConfigName(const wchar_t* name)
{
	const size_t n = name ? wcslen(name) : 0;
	static const wchar_t kSuffix[] = L"-restricted";
	const size_t k = (sizeof(kSuffix) / sizeof(kSuffix[0])) - 1;
	return n > k && wcscmp(name + n - k, kSuffix) == 0;
}

static void TickRestoreRegularMode()
{
	static ULONGLONG s_Next = 0;
	const ULONGLONG now = GetTickCount64();
	if (now < s_Next) return;
	s_Next = now + 2000;
	if (CustomMatch::Busy()) return;
	USheikMatchmakingCallbacks* mm = LiveMatchmakingCallbacks();
	USheikGameInstance* gi = FindLiveObject<USheikGameInstance>();
	if (!mm || !gi || mm->bIsInMatchmaking) return;
	if (!mm->CurrentMatchConfig.Data() || !IsRestrictedConfigName(mm->CurrentMatchConfig.Data())) return;

	auto enabledRegular = [&](const wchar_t* name) -> const FString* {
		if (!name || !*name || IsRestrictedConfigName(name)) return nullptr;
		for (int32_t ci = 0; ci < mm->MatchmakingConfigs.Count(); ++ci)
		{
			const FMatchmakingConfiguration& c = mm->MatchmakingConfigs[ci];
			if (c.bIsEnabled && c.ConfigurationName.Data() && wcscmp(c.ConfigurationName.Data(), name) == 0)
				return &c.ConfigurationName;
		}
		return nullptr;
	};
	const FString* pick = nullptr;
	if (gi->SheikSavedSettings) pick = enabledRegular(gi->SheikSavedSettings->LastPlayedMatchmakingConfig.Data());
	if (!pick) pick = enabledRegular(L"battleroyale-solo");
	for (int32_t ci = 0; !pick && ci < mm->MatchmakingConfigs.Count(); ++ci)
		pick = enabledRegular(mm->MatchmakingConfigs[ci].ConfigurationName.Data());
	if (!pick) return;

	const std::string was = NarrowFStr(mm->CurrentMatchConfig);
	if (!SetEngineFString(&mm->CurrentMatchConfig, pick->Data(), pick->Count())) return;
	SetEngineFString(&gi->CozmoMatchmakingConfig, pick->Data(), pick->Count());
	if (gi->SheikSavedSettings && IsRestrictedConfigName(gi->SheikSavedSettings->LastPlayedMatchmakingConfig.Data()))
		SetEngineFString(&gi->SheikSavedSettings->LastPlayedMatchmakingConfig, pick->Data(), pick->Count());
	const bool card = RefreshModeCard();
	RVLog::Line("GAME_MODE", "Back at the menu on custom config " + was + " - restored " + NarrowFStr(*pick) +
		(card ? " and refreshed the mode card" : " (no mode card up yet)"));
}

static void KickDownloadsInner()
{
	static ULONGLONG s_Next = 0;
	static USheikPlayerDataManager* s_PDM = nullptr;
	static ULONGLONG s_DlWaitStart = 0;
	static ULONGLONG s_DlLastFire = 0;   // last DownloadPlayerData request
	const ULONGLONG now = GetTickCount64();
	{
		static ULONGLONG s_EntryLog = 0;
		if (now >= s_EntryLog)
		{
			s_EntryLog = now + 15000;
			Say("Kick entry state=" + std::to_string(g_KickState) +
				" nextIn=" + std::to_string(s_Next > now ? (s_Next - now) / 1000 : 0) + "s");
		}
	}
	if (now < s_Next || g_KickState >= 99) return; // 8 is the wait state; 99 = done

	USheikGameInstance* gi = FindLiveObject<USheikGameInstance>();
	if (!gi)
	{
		static ULONGLONG s_NullLog = 0;
		if (now >= s_NullLog) { s_NullLog = now + 30000; Say("KickDownloads: GameInstance NULL (state " + std::to_string(g_KickState) + ")"); }
		s_Next = now + 2000; return;
	}

	// Every launch starts on Solo (user choice 2026-09-30), not the last mode played:
	// seed Solo into the saved LastPlayedMatchmakingConfig as soon as the settings exist,
	// before the landing page is built. The state-9 restore then commits it as the
	// current mode (it checks Solo is an enabled config - if Solo is switched off it falls
	// through to the native resolver / first enabled config). Also covers new players,
	// who have nothing saved until their first match.
	static bool s_SeededLastMode = false;
	if (!s_SeededLastMode && gi->SheikSavedSettings)
	{
		s_SeededLastMode = true;
		FString& last = gi->SheikSavedSettings->LastPlayedMatchmakingConfig;
		static const wchar_t kSolo[] = L"battleroyale-solo";
		if (!last.Data() || last.Count() <= 1 || wcscmp(last.Data(), kSolo) != 0)
		{
			const std::string was = (last.Data() && last.Count() > 1) ? NarrowFStr(last) : std::string("(none)");
			if (SetEngineFString(&last, kSolo, (int32_t)(sizeof(kSolo) / sizeof(kSolo[0]))))
				RVLog::Line("GAME_MODE", "Starting mode set to battleroyale-solo (was " + was + ")");
		}
	}

	// Early mode-config refresh (independent of the staged kicks): the
	// landing page binds its mode card and party bar once at construct. The
	// boot-time config fetch fails pre-auth ("User is not authenticated" ->
	// default configs), and the state-7 refresh lands ~30s later â€” after the
	// screen already built with placeholders. Fire the instant the callbacks
	// object exists and guest auth has been accepted.
	// The refresh itself is a blocking backend request inside the game (sign-in freeze, 2026-11-21):
	// fetch the list on a worker thread first (MmPrefetch) and fire the refresh once it is back, so the
	// game gets the answer without waiting. If the worker is still out after 8 s, or the prefetch is
	// unavailable or failed, the refresh runs as before (the game's own request).
	static bool s_EarlyRefreshed = false;
	static ULONGLONG s_PrefetchAt = 0;
	if (!s_EarlyRefreshed && g_GuestAuthDone.load())
	{
		if (!s_PrefetchAt)
		{
			s_PrefetchAt = now;
			if (!MmPrefetch::Start()) Say("KickDownloads: mode list prefetch unavailable - refresh fetches it itself");
		}
		const bool waiting = MmPrefetch::State() == 1 && now - s_PrefetchAt < 8000;
		if (MmPrefetch::State() == 4)
		{
			// The game ran its own refresh after sign-in and already took the ready answer - done.
			s_EarlyRefreshed = true;
			RVLog::Line("MODECFG", "Early mode list refresh skipped: the game's own refresh already used the post-sign-in answer");
		}
		else if (!waiting)
		{
			LARGE_INTEGER q0, q1, q2, fq;
			QueryPerformanceFrequency(&fq);
			QueryPerformanceCounter(&q0);
			USheikMatchmakingCallbacks* mm = FindLiveObject<USheikMatchmakingCallbacks>();
			UFunction* fn = mm ? UObject::FindObject<UFunction>(
				"Function Sheik.SheikMatchmakingCallbacks.RefreshMatchmakingConfigsList") : nullptr;
			QueryPerformanceCounter(&q1);
			if (mm && fn)
			{
				const int pf = MmPrefetch::State();
				s_EarlyRefreshed = GuardedProcessEvent(mm, fn, nullptr);
				QueryPerformanceCounter(&q2);
				const auto msOf = [&](const LARGE_INTEGER& a, const LARGE_INTEGER& b) {
					return std::to_string((int)((b.QuadPart - a.QuadPart) * 1000 / fq.QuadPart)); };
				Say("KickDownloads: early RefreshMatchmakingConfigsList (post-auth)");
				RVLog::Line("MODECFG", "Early mode list refresh: lookups " + msOf(q0, q1) + " ms, native refresh " + msOf(q1, q2) +
					" ms on the game thread (" + (pf == 2 ? "answer was ready, fetched in " + std::to_string(MmPrefetch::FetchMs()) + " ms off the game thread"
						: pf == 1 ? "worker still out after 8 s - game's own request" : pf == 3 ? "worker failed - game's own request"
						: "prefetch unavailable - game's own request") + ", " + std::to_string(now - s_PrefetchAt) + " ms after sign-in)");
			}
		}
	}

	// One-shot CharacterProfile upload: the backend serves a naked default
	// profile (BS_Default / empty Accessories) until a player data upload
	// lands, which leaves the title card character undressed and makes the
	// game generate a random body each session. Once player data is
	// downloaded and the local USheikPlayerData holds a real dressed loadout,
	// push it back through the native upload so the profile persists —
	// identical to what a locker save does in retail.
	static ULONGLONG s_ProfileUploadAt = 0;
	static bool s_ProfileUploaded = false;
	if (!s_ProfileUploaded && s_ProfileUploadAt != 0 && now >= s_ProfileUploadAt)
	{
		auto pds = UObject::FindObjects<USheikPlayerData>();
		USheikPlayerData* pd = (!pds.empty() && pds.back() &&
				pds.back()->GetName().find("Default__") == std::string::npos)
			? pds.back() : nullptr;
		bool real = false;
		if (pd)
		{
			FCharacterLoadout active = pd->GetActiveCharacterLoadoutBP();
			real = PartyLoadoutNameIsReal(active.BodyShapeId) ||
				PartyLoadoutNameIsReal(active.HeadShapeId) ||
				PartyLoadoutNameIsReal(active.SkinColorId);
		}
		if (real && s_PDM)
		{
			if (UFunction* fn = UObject::FindObject<UFunction>(
					"Function Sheik.SheikPlayerDataManager.UploadCharacterProfileData"))
			{
				unsigned char buf[16] = {};
				const bool ok = GuardedProcessEvent(s_PDM, fn, buf);
				s_ProfileUploaded = true;
				Say(std::string("KickDownloads: UploadCharacterProfileData ok=") +
					(ok ? "Y" : "N") + " ret=" + (buf[0] ? "true" : "false"));
			}
			else
			{
				s_ProfileUploaded = true;
				Say("KickDownloads: UploadCharacterProfileData not found");
			}
		}
		else
		{
			s_ProfileUploadAt = now + 5000; // loadout not ready yet; retry
		}
	}

	switch (g_KickState)
	{
	case 0:
		// Wait for the rep system to exist (created with the game instance).
		if (!FindLiveObject<USheikRepSystem>()) { s_Next = now + 2000; return; }
		Say("KickDownloads: RepSystem + GameInstance live");
		g_KickState = 1; s_Next = now + 500;
		return;
	case 1:
		s_PDM = gi->PlayerDataManager; // SDK field at +0x0C10
		if (!s_PDM) { s_Next = now + 2000; return; }
		if (UFunction* fn = UObject::FindObject<UFunction>(
				"Function Sheik.SheikPlayerDataManager.DownloadPlayerDataDirectlyToTheClient"))
		{
			unsigned char buf[16] = {};
			GuardedProcessEvent(s_PDM, fn, buf);
			Say(std::string("KickDownloads: DownloadPlayerDataDirectlyToTheClient ret=") +
				(buf[0] ? "true" : "false"));
		}
		else Say("KickDownloads: DownloadPlayerDataDirectlyToTheClient not found");
		s_DlWaitStart = now;
		s_DlLastFire = now;
		// Check for the data every second (the lobby continues the moment it
		// lands); a new request goes out at most every 6 s - see case 8.
		g_KickState = 8; s_Next = now + 1000;
		return;
	case 8:
	{
		s_PDM = gi->PlayerDataManager;
		if (!s_PDM) { s_Next = now + 2000; return; }
		bool downloaded = false;
		bool fnFound = false;
		if (UFunction* fn = UObject::FindObject<UFunction>(
				"Function Sheik.SheikPlayerDataManager.HasPlayerDataDownloadedAtLeastOnce"))
		{
			fnFound = true;
			unsigned char buf[16] = {};
			if (GuardedProcessEvent(s_PDM, fn, buf)) downloaded = buf[0] != 0;
		}
		static ULONGLONG s_PollLog = 0;
		if (now >= s_PollLog)
		{
			s_PollLog = now + 15000;
			Say("KickDownloads: state8 poll fn=" + std::string(fnFound ? "Y" : "N") +
				" downloaded=" + (downloaded ? "Y" : "N") +
				" elapsed=" + std::to_string((now - s_DlWaitStart) / 1000) + "s");
		}
		if (downloaded)
		{
			Say("KickDownloads: player data downloaded - rep/progression next");
			if (s_ProfileUploadAt == 0) s_ProfileUploadAt = now + 10000;
			g_KickState = 2; s_Next = now + 1500;
			return;
		}
		if (now - s_DlWaitStart > 120000)
		{
			RVLog::Line("PROFILE", "Player data not ready; retrying without starting dependent uploads");
			g_KickState = 1; s_Next = now + 5000;
			return;
		}
		// Early attempts can fail while the OSS local user registers; re-fire -
		// but give each request 6 s to answer before sending another, so a slow
		// response is not restarted or piled on.
		if (now - s_DlLastFire >= 6000)
		{
			if (UFunction* fn = UObject::FindObject<UFunction>(
					"Function Sheik.SheikPlayerDataManager.DownloadPlayerDataDirectlyToTheClient"))
			{
				unsigned char buf[16] = {};
				GuardedProcessEvent(s_PDM, fn, buf);
			}
			s_DlLastFire = now;
		}
		s_Next = now + 1000;
		return;
	}
	case 2:
	{
		USheikRepSystem* rep = FindLiveObject<USheikRepSystem>();
		if (!rep) { s_Next = now + 2000; return; }
		unsigned char repParams[12] = { 0,0,0,0, 0xff,0xff,0xff,0xff, 0xff,0xff,0xff,0xff };
		const int ok = TryCallClientLoadRepData(rep, gi, repParams);
		Say(std::string("KickDownloads: ClientLoadRepData ") +
			(ok ? "returned ok" : "faulted/failed") +
			", RepTitleStorageInterface=" +
			(rep->SheikRepTitleStorageInterface ? "SET" : "NULL"));
		g_KickState = 3; s_Next = now + 3500;
		return;
	}
	case 3:
		// Prime progressiondata.json through the real title-storage route so
		// the progression exec finds it in the cache (it does not fetch).
		if (UFunction* fn = UObject::FindObject<UFunction>(
				"Function IGCozmoCommon.IGCozmoCommonTitleStorage.DownloadFileToMemory"))
		{
			UObject* lib = nullptr;
			if (UClass* cls = UObject::FindClass("Class IGCozmoCommon.IGCozmoCommonTitleStorage"))
				for (UObject* o : UObject::FindObjects<UObject>())
					if (o && o->IsA(cls)) { lib = o; break; }
			if (lib)
			{
				static wchar_t kFile[] = L"progressiondata.json";
				struct {
					struct { void* Data; int32_t Num; int32_t Max; } Filename;
					unsigned char Callback[0x10];
					struct { void* Data; int32_t Num; int32_t Max; } ErrorString;
					bool ReturnValue;
				} p = {};
				p.Filename.Data = kFile;
				p.Filename.Num = p.Filename.Max = static_cast<int32_t>(sizeof(kFile) / sizeof(wchar_t));
				GuardedProcessEvent(lib, fn, &p);
				Say(std::string("KickDownloads: DownloadFileToMemory(progressiondata) ret=") +
					(p.ReturnValue ? "true" : "false"));
			}
			else Say("KickDownloads: IGCozmoCommonTitleStorage instance not found");
		}
		else Say("KickDownloads: DownloadFileToMemory not found");
		g_KickState = 4; s_Next = now + 3500;
		return;
	case 4:
	{
		if (UFunction* fn = UObject::FindObject<UFunction>(
				"Function Sheik.SheikGameInstance.ExecDownloadProgressionDataTitleStorage"))
		{
			GuardedProcessEvent(gi, fn, nullptr);
			Say("KickDownloads: ExecDownloadProgressionDataTitleStorage called");
		}
		Say("KickDownloads: LoadProgressionData ret=" +
			std::to_string(LoadProgressionDataLeaf(gi->ProgressionSystem)));
		if (UFunction* fn = UObject::FindObject<UFunction>(
				"Function Sheik.SheikGameInstance.ExecTitleCard_DownloadTitleCardLoadout"))
		{
			GuardedProcessEvent(gi, fn, nullptr);
			Say("KickDownloads: ExecTitleCard_DownloadTitleCardLoadout called");
		}
		// Boot fired stats + entitlements fetches BEFORE guest auth landed
		// ("User is not authenticated") and never retried them — that is why
		// Title Card records / Battle Pass / store-wallet only populate after
		// a match quit re-runs the same tasks post-auth. Re-fire them here on
		// the same PlayerDataManager that owns the download pipeline.
		if (s_PDM)
		{
			if (UFunction* fn = UObject::FindObject<UFunction>(
					"Function Sheik.SheikPlayerDataManager.DownloadServerTrackedStatsDirectlyToClient"))
			{
				unsigned char buf[16] = {};
				GuardedProcessEvent(s_PDM, fn, buf);
				Say("KickDownloads: DownloadServerTrackedStatsDirectlyToClient called");
			}
			else Say("KickDownloads: DownloadServerTrackedStatsDirectlyToClient not found");
			if (UFunction* fn = UObject::FindObject<UFunction>(
					"Function Sheik.SheikPlayerDataManager.DownloadClientTrackedStatsSinglePlayer"))
			{
				unsigned char buf[16] = {};
				GuardedProcessEvent(s_PDM, fn, buf);
				Say("KickDownloads: DownloadClientTrackedStatsSinglePlayer called");
			}
			else Say("KickDownloads: DownloadClientTrackedStatsSinglePlayer not found");
			// Format probe: makes the client serialize its real stat_items
			// string so the backend can mirror it in get-stats.
			if (UFunction* fn = UObject::FindObject<UFunction>(
					"Function Sheik.SheikPlayerDataManager.UploadClientTrackedStatsAllPlayers"))
			{
				unsigned char buf[16] = {};
				GuardedProcessEvent(s_PDM, fn, buf);
				Say("KickDownloads: UploadClientTrackedStatsAllPlayers called");
			}
			else Say("KickDownloads: UploadClientTrackedStatsAllPlayers not found");
		}
		else Say("KickDownloads: PlayerDataManager NULL");
		// Title Card "Game Records": the career/seasonal stats download only
		// runs from the quit-match frontend reload; the two PDM calls above
		// don't reach /stats/get-stats on first load, so the Career screen
		// spins on HaveCareerScreenStatsLoaded. Drive the exec manager's
		// client download (DownloadSinglePlayer_Client -> BeginDownload) plus
		// the past-season fetch the screen reads (ESI_Season1).
		// (The ExecManager exec wrappers don't exist in shipping - ExecManager
		// is NULL - so call the native DownloadStatsSingle_Client directly.)
		Say("KickDownloads: DownloadStatsSingle_Client ret=" +
			std::to_string(DownloadStatsSingleClientLeaf(s_PDM)));
		if (UFunction* fn = UObject::FindObject<UFunction>(
				"Function IGCozmoCommon.IGCozmoCommonEntitlements.QueryEntitlements"))
		{
			UObject* lib = nullptr;
			if (UClass* cls = UObject::FindClass("Class IGCozmoCommon.IGCozmoCommonEntitlements"))
				for (UObject* o : UObject::FindObjects<UObject>())
					if (o && o->IsA(cls)) { lib = o; break; }
			if (lib)
			{
				// USheikStoreSystem's OnQueryEntitlementsComplete (exe+0x142FE60)
				// only unlocks the wallet and sets its ready flag (wallet+0x88)
				// for Namespace == "game-item"; a SHEIK-only query completes
				// but the store ignores it, leaving the wallet not-ready - which
				// also blocks USheikNoticesManager::GetProcessedNotices (it
				// requires the frontend store's wallet ready), so the billboard
				// showed "No Billboard Data Available!" on first load.
				static wchar_t kNsSheik[] = L"SHEIK";
				static wchar_t kNsGameItem[] = L"game-item";
				struct NsArg { wchar_t* data; int32_t len; };
				const NsArg namespaces[] = {
					{ kNsSheik, static_cast<int32_t>(sizeof(kNsSheik) / sizeof(wchar_t)) },
					{ kNsGameItem, static_cast<int32_t>(sizeof(kNsGameItem) / sizeof(wchar_t)) } };
				for (const NsArg& ns : namespaces)
				{
					struct {
						struct { void* Data; int32_t Num; int32_t Max; } Namespace;
						unsigned char Callback[0x10];
						struct { void* Data; int32_t Num; int32_t Max; } ErrorString;
						bool ReturnValue;
					} p = {};
					p.Namespace.Data = ns.data;
					p.Namespace.Num = p.Namespace.Max = ns.len;
					GuardedProcessEvent(lib, fn, &p);
					Say(std::string("KickDownloads: QueryEntitlements(") +
						(ns.data == kNsSheik ? "SHEIK" : "game-item") + ") ret=" +
						(p.ReturnValue ? "true" : "false"));
				}
			}
			else Say("KickDownloads: IGCozmoCommonEntitlements instance not found");
		}
		else Say("KickDownloads: QueryEntitlements not found");
		g_KickState = 5; s_Next = now + 2000;
		return;
	}
	case 5:
	{
		// Wallet: SyncOfflinePurchases dies at GetPlatformAuthToken (no EOS),
		// so WalletToDataAssetMap never fills and IsWalletAssetUnlocked reports
		// "Wallet System is not ready" — blocking Title Card customize and
		// owned-item checks. QueryEntitlements (state 4) filled the cozmo
		// entitlement cache; BuildMapping rebuilds the wallet map from it.
		static bool s_WalletMapped = false;
		if (!s_WalletMapped)
		{
			if (USheikWalletSystem* ws = FindLiveObject<USheikWalletSystem>())
			{
				if (UFunction* fn = UObject::FindObject<UFunction>(
						"Function Sheik.SheikWalletSystem.BuildMapping"))
				{
					GuardedProcessEvent(ws, fn, nullptr);
					s_WalletMapped = true;
					Say("KickDownloads: Wallet BuildMapping called");
				}
			}
			else Say("KickDownloads: SheikWalletSystem not found");
		}
		// UI manifest: notices, game-mode module data, feature entitlements,
		// RMT categories â€” releases the frontend OnDataRetrieved gate.
		USheikUITitleStorageInterface* ui = gi->UITitleStorageInterface; // +0x0C28
		if (!ui)
		{
			if (UFunction* fn = UObject::FindObject<UFunction>(
					"Function Sheik.SheikGameInstance.GetUITitleStorageInterface"))
			{
				unsigned char buf[64] = {};
				if (GuardedProcessEvent(gi, fn, buf))
					ui = *reinterpret_cast<USheikUITitleStorageInterface**>(buf);
			}
		}
		if (ui)
		{
			if (UFunction* fn = UObject::FindObject<UFunction>(
					"Function Sheik.SheikUITitleStorageInterface.RequestUIData"))
			{
				USheikUITitleStorageInterface_RequestUIData_Params params{};
				const bool accepted = GuardedProcessEvent(ui, fn, &params) && params.ReturnValue;
				RVLog::Line("LOBBY", std::string("RequestUIData accepted=") + (accepted ? "true" : "false"));
				if (!accepted) { s_Next = now + 5000; return; }
			}
			else { s_Next = now + 2000; return; }
		}
		else { s_Next = now + 2000; return; }
		g_KickState = 7; s_Next = now + 1000;
		return;
	}
	case 7:
	{
		// The client fetched matchmaking configs at boot BEFORE guest auth
		// landed ("User is not authenticated" -> default configs). Re-fire the
		// refresh now so mode tiles bind to the real configurations â€” skipped
		// when the early post-auth refresh above already ran.
		if (s_EarlyRefreshed)
		{
			g_KickState = 9; s_Next = now + 2000;
			return;
		}
		// The early refresh is still waiting on its off-thread fetch (at most 8 s): let it fire with
		// the ready answer instead of making a blocking request here.
		if (MmPrefetch::State() == 1 && s_PrefetchAt && now - s_PrefetchAt < 8000) { s_Next = now + 500; return; }
		USheikMatchmakingCallbacks* mm = FindLiveObject<USheikMatchmakingCallbacks>();
		if (mm)
		{
			if (UFunction* fn = UObject::FindObject<UFunction>(
					"Function Sheik.SheikMatchmakingCallbacks.RefreshMatchmakingConfigsList"))
			{
				GuardedProcessEvent(mm, fn, nullptr);
				Say("KickDownloads: RefreshMatchmakingConfigsList called");
			}
			else Say("KickDownloads: RefreshMatchmakingConfigsList not found");
		}
		else Say("KickDownloads: MatchmakingCallbacks NULL");
		g_KickState = 9; s_Next = now + 3000; // let the refreshed list land
		return;
	}
	case 9:
	{
		// The landing-page mode card ("Solo / Battle Royale / R Change Mode")
		// binds USheikMatchmakingCallbacks::CurrentMatchConfig (+0x128) â€”
		// empty until the user picks a mode, so the card never renders.
		// Once MatchmakingConfigs (+0x188) has entries, commit the first
		// config name through an engine-allocated FString.
		USheikMatchmakingCallbacks* mm = FindLiveObject<USheikMatchmakingCallbacks>();
		if (!mm) { s_Next = now + 2000; return; }
		const int count = mm->MatchmakingConfigs.Count();
		Say("KickDownloads: MatchmakingConfigs=" + std::to_string(count));
		for (int32_t ci = 0; ci < count && ci < 6; ++ci)
		{
			const FMatchmakingConfiguration& c = mm->MatchmakingConfigs[ci];
			auto narrow = [](const FString& s) {
				std::string out;
				if (s.Data())
					for (int32_t i = 0; i + 1 < s.Count() && i < 48; ++i)
						out += (s.Data()[i] >= 32 && s.Data()[i] < 127)
							? static_cast<char>(s.Data()[i]) : '?';
				return out; };
			std::string props;
			for (int32_t pi = 0; pi < c.GameProperties.Count(); ++pi)
			{
				const FGameProperty& gp = c.GameProperties[pi];
				if (pi) props += ";";
				props += narrow(gp.Key) + "=" + narrow(gp.Value);
			}
			Say("KickDownloads:   cfg[" + std::to_string(ci) + "] name='" +
				narrow(c.ConfigurationName) + "' display='" + narrow(c.DisplayName) +
				"' type='" + narrow(c.ConfigurationType) + "' enabled=" +
				std::to_string(c.bIsEnabled ? 1 : 0) + " teamSize=" +
				std::to_string(c.TeamSize) + " props=[" + props + "]");
		}
		if (count > 0)
		{
			USheikUITitleStorageInterface* ui = gi->UITitleStorageInterface;
			const int completed = CompleteEmptyLegalDocRequest(ui);
			if (completed == 1)
				RVLog::Line("LOBBY", "Completed native UI retrieval after removing the sole empty legal-document request");
			else if (completed < 0)
			{
				static int lastFailure = 0;
				if (lastFailure != completed)
					RVLog::Line("LOBBY", "Empty legal-document completion guard failed: " + std::to_string(completed));
				lastFailure = completed;
			}
			if (!ui || !ui->IsDataRetrievalComplete())
			{
				g_KickState = 5; s_Next = now + 5000;
				return;
			}
			if (mm->CurrentMatchConfig.Count() <= 1)
			{
				// Restore the player's last-played mode first: SheikSavedSettings
				// persists LastPlayedMatchmakingConfig across sessions, so commit
				// it when it still maps to an enabled config. Falls through to
				// the native resolver when absent or stale.
				bool initialized = false;
				if (gi->SheikSavedSettings)
				{
					const FString& last =
						gi->SheikSavedSettings->LastPlayedMatchmakingConfig;
					if (last.Data() && last.Count() > 1)
						for (int32_t ci = 0; ci < count; ++ci)
						{
							const FMatchmakingConfiguration& c =
								mm->MatchmakingConfigs[ci];
							if (c.bIsEnabled && c.ConfigurationName.Data() &&
								wcscmp(c.ConfigurationName.Data(), last.Data()) == 0)
							{
								initialized = SetEngineFString(
									&mm->CurrentMatchConfig, last.Data(), last.Count());
								if (initialized)
								{
									SetEngineFString(&gi->CozmoMatchmakingConfig,
										last.Data(), last.Count());
									RVLog::Line("GAME_MODE",
										"Restored last-played mode: " + NarrowFStr(last));
								}
								break;
							}
						}
				}
				if (!initialized)
				{
					FString selected{};
					mm->GetUpdatedCurrentMatchConfig(&selected);
					static bool s_ModeSelDumped = false;
					if (!s_ModeSelDumped)
					{
						s_ModeSelDumped = true;
						DumpModeSelectionState(mm, gi, selected);
					}
					initialized = selected.Data() && selected.Count() > 1 &&
						SetEngineFString(&mm->CurrentMatchConfig, selected.Data(), selected.Count());
					if (initialized)
					{
						SetEngineFString(&gi->CozmoMatchmakingConfig,
							selected.Data(), selected.Count());
						RVLog::Line("GAME_MODE", "Initial mode selected by native config resolver");
					}
					if (selected.Data()) EngineFree(selected.Data());
				}
				if (!initialized)
				{
					// A brand-new player: no LastPlayedMatchmakingConfig saved yet (it's written
					// after the first match), and the native resolver returns nothing because the
					// game still counts them as onboarding (skill data onboardingGraduation 5,
					// currentMatchCounter 0) and the backend offers no onboarding-type config.
					// Without this the card stayed "Tab Label / Hmmm" with no Change Mode on
					// every first launch. Default to Solo, else the first enabled config.
					int32_t pick = -1;
					for (int32_t ci = 0; ci < count; ++ci)
					{
						const FMatchmakingConfiguration& c = mm->MatchmakingConfigs[ci];
						if (!c.bIsEnabled || !c.ConfigurationName.Data() || c.ConfigurationName.Count() <= 1)
							continue;
						if (pick < 0) pick = ci;
						if (wcscmp(c.ConfigurationName.Data(), L"battleroyale-solo") == 0) { pick = ci; break; }
					}
					if (pick >= 0)
					{
						const FString& name = mm->MatchmakingConfigs[pick].ConfigurationName;
						initialized = SetEngineFString(&mm->CurrentMatchConfig, name.Data(), name.Count());
						if (initialized)
						{
							SetEngineFString(&gi->CozmoMatchmakingConfig, name.Data(), name.Count());
							RVLog::Line("GAME_MODE", "New player (no saved or resolved mode) - defaulted to " + NarrowFStr(name));
						}
					}
				}
				if (!initialized) { s_Next = now + 2000; return; }
			}
			// Diagnostics only: the mode card fills in after a match (the landing page is
			// rebuilt with everything loaded) but not on the first boot. Dump every function
			// on the Play button + landing page, and what each calls, to find its refresh.
			if (NativeDiagnosticsEnabled())
			{
				static bool s_CardDumped = false;
				if (!s_CardDumped)
				{
					s_CardDumped = true;
					for (UFunction* f : UObject::FindObjects<UFunction>())
					{
						if (!f) continue;
						const std::string full = f->GetFullName();
						if (full.find("WBP_Sheik_PlayButton_C.") != std::string::npos ||
							full.find("WBP_Sheik_ScreenLandingPage_C.") != std::string::npos)
						{
							Say("CARDFN " + full);
							DumpFunctionScript(f);
						}
					}
				}
			}
			g_KickState = 11; s_Next = now + 500; // refresh the mode card, then done
			return;
		}
		RVLog::Line("GAME_MODE", "No configurations received; retrying native refresh");
		s_EarlyRefreshed = false;
		g_KickState = 7; s_Next = now + 5000;
		return;
	}
	case 11:
	{
		// The mode card (WBP_Sheik_PlayButton) runs SetupPlayButton -> SetModeLabel +
		// UpdateChangeModeButton once, when the landing page is built. On a fresh boot that is
		// before the configs / current mode land, so it kept "Tab Label / Hmmm" and hid
		// Change Mode until the page was rebuilt after a match. Re-run them now.
		static int s_CardTries = 0;
		const bool anyCard = RefreshModeCard();
		if (anyCard)
		{
			RVLog::Line("GAME_MODE", "Mode card refreshed after the configs landed");
			g_KickState = 99;
		}
		else if (++s_CardTries >= 15) { Say("cardrefresh: no live WBP_Sheik_PlayButton_C - giving up"); g_KickState = 99; }
		else s_Next = now + 2000;
		return;
	}
	case 10:
	{
		// The landing page + party bar build before auth/configs/roster land
		// and bind once at construct -> permanent placeholder labels. Re-fire
		// their bound update handlers so the BP re-reads current state.
		struct { const char* cls; const char* fn; bool arg; } kCalls[] = {
			{ "WBP_Sheik_PartySystem_C", "OnPartyUpdated", false },
			{ "WBP_Sheik_PartySystem_C", "OnPartyCreated", false },
			{ "WBP_Sheik_GameModesScreen_C", "OnPartyUpdated", false },
			{ "WBP_Sheik_ScreenLandingPage_C",
			  "BndEvt__WBP_Sheik_PartySystem_K2Node_ComponentBoundEvent_0_LocalPlayerIsPartyLeaderOrSolo__DelegateSignature", true },
		};
		auto& robjs = UObject::GetGlobalObjects();
		for (const auto& kc : kCalls)
		{
			bool fired = false, found = false;
			for (int32_t i = 0; i < robjs.Count(); ++i)
			{
				UObject* o = robjs.GetByIndex(i);
				if (!o || !o->Class) continue;
				if (o->Class->GetName() != kc.cls) continue;
				const std::string oname = o->GetName();
				if (oname.find("Default__") != std::string::npos) continue;
				found = true;
				// Resolve the handler UFunction on the object's own class â€”
				// package paths for BP widgets don't match FindClass input.
				UFunction* fn = nullptr;
				for (UStruct* s = o->Class; s && !fn; s = s->SuperField)
					for (UField* c = s->Children; c; c = c->Next)
						if (c->GetName() == kc.fn)
						{ fn = static_cast<UFunction*>(c); break; }
				if (!fn) { Say(std::string("rebind: no fn ") + kc.fn); continue; }
				unsigned char params[64] = {};
				if (kc.arg) params[0] = 1; // bIsLeaderOrSolo = true
				if (GuardedProcessEvent(o, fn, params))
				{
					fired = true;
					Say("rebind: fired " + o->Class->GetName() +
						"::" + fn->GetName() + " on " + oname);
				}
			}
			if (!found)
				Say(std::string("rebind: no live ") + kc.cls);
			else if (!fired)
				Say(std::string("rebind: calls failed for ") + kc.cls);
		}
		g_KickState = 99;
		return;
	}
	}
}

static void LogKickFault()
{
	Say("KickDownloads FAULTED at state " + std::to_string(g_KickState));
}

static void KickDownloadsTick()
{
	__try { KickDownloadsInner(); }
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		static ULONGLONG s_FaultLog = 0;
		const ULONGLONG now = GetTickCount64();
		if (now >= s_FaultLog)
		{
			s_FaultLog = now + 30000;
			LogKickFault();
		}
	}
}

// ---------------------------------------------------------------------------
// EOS_Lobby_CreateLobby -> deferred EOS_InvalidUser (ported from the full
// client's CozmoBypass.cpp â€” the GN-00-1 fix).
//
// The startup Task_CreateParty calls EOS_Lobby_CreateLobby. With no platform
// handle the real SDK leaves the completion callback pending forever, so the
// task never finishes failing and the client keeps stale "in a group" state:
// GN-00-1 blocks Solos matchmaking and the in-game HUD renders party slots.
// Firing EOS_InvalidUser (17) on the next game-thread tick â€” matching the
// real SDK's async behavior â€” lets the task complete as a normal failure.
// ---------------------------------------------------------------------------
struct DeferredLobbyCallback { void* CompletionDelegate; void* ClientData; bool Active; };
static DeferredLobbyCallback g_DeferredLobbyCallbacks[4];

static int Hook_EOS_Lobby_CreateLobby(void*, const void*, void* clientData, void* completionDelegate)
{
	Say("EOS_Lobby_CreateLobby intercepted - deferring EOS_InvalidUser callback");
	if (completionDelegate)
		for (auto& slot : g_DeferredLobbyCallbacks)
			if (!slot.Active)
			{
				slot.CompletionDelegate = completionDelegate;
				slot.ClientData = clientData;
				slot.Active = true;
				break;
			}
	return 0; // EOS_Success â€” the async callback carries the real result
}

// Fired from the game-thread tick (the real SDK calls back asynchronously).
static void FireDeferredLobbyCallbacks()
{
	struct LobbyCallbackInfo {
		int32_t  ResultCode;   // +0x00  (17 = EOS_InvalidUser)
		int32_t  Padding;      // +0x04
		void*    ClientData;   // +0x08
		const char* LobbyId;   // +0x10
		char     Extra[0x40];  // pad generously
	};
	for (auto& slot : g_DeferredLobbyCallbacks)
	{
		if (!slot.Active) continue;
		slot.Active = false;
		void* delegate = slot.CompletionDelegate;
		void* clientData = slot.ClientData;
		LobbyCallbackInfo info = {};
		info.ResultCode = 17;
		info.ClientData = clientData;
		info.LobbyId = nullptr;
		reinterpret_cast<void(*)(const LobbyCallbackInfo*)>(delegate)(&info);
	}
}

static void InstallEOSLobbyHook()
{
	static bool s_Done = false;
	if (s_Done) return;
	HMODULE eos = GetModuleHandleW(L"EOSSDK-Win64-Shipping.dll");
	if (!eos) return; // retried from the tick until the module lands
	s_Done = true;
	if (auto p = GetProcAddress(eos, "EOS_Lobby_CreateLobby"))
	{
		if (MH_CreateHook(p, &Hook_EOS_Lobby_CreateLobby, nullptr) == MH_OK &&
			MH_EnableHook(p) == MH_OK)
			Say("EOS_Lobby_CreateLobby connected -> deferred EOS_InvalidUser");
		else
			Say("EOS_Lobby_CreateLobby handler FAILED");
	}
	else Say("EOS_Lobby_CreateLobby export not found");
}

// ---------------------------------------------------------------------------
// Backend friend roster â€” direct feed, no EOS. The EOS backend is dead and
// the launcher path never used it either: a worker thread runs its own guest
// auth + /friends/get-friends over WinHTTP, and the roster is pushed straight
// into the native social widgets on the game thread through the widget's own
// OnGetSocialData â€” the same entry point the live backend used (the
// launcher-mirror approach from the full client's FriendsUI).
// ---------------------------------------------------------------------------
static std::string GuestNameUtf8()
{
	const std::wstring& w = ResolvedGuestName();
	return std::string(w.begin(), w.end());
}

// One roster row. Strings are wide because the FString fields handed to the
// widgets borrow these buffers â€” they must be stable wchar_t storage.
struct FUiFriend { std::wstring Id; std::wstring Name; bool Online; };

// Worker-owned snapshot; the game thread copies it into s_UiFriends.
static std::vector<FUiFriend> s_BackendFriends;
static std::mutex s_FriendsMutex;
static std::atomic<uint64_t> s_FriendsGen{ 0 };

// Game-thread-owned roster. std::list nodes never move, and retired rosters
// are kept alive so a widget still holding an old FString reads valid memory
// until the next inject replaces the pointers.
static std::list<FUiFriend> s_UiFriends;
static std::deque<std::list<FUiFriend>> s_RetiredUiFriends;
static uint64_t s_UiFriendsGen = 0;

static const std::list<FUiFriend>& UiRoster()
{
	const uint64_t gen = s_FriendsGen.load();
	if (gen == s_UiFriendsGen) return s_UiFriends;
	std::list<FUiFriend> next;
	{
		std::lock_guard<std::mutex> lk(s_FriendsMutex);
		for (const auto& f : s_BackendFriends)
			next.push_back(f);
	}
	if (!s_UiFriends.empty()) s_RetiredUiFriends.push_back(std::move(s_UiFriends));
	s_UiFriends = std::move(next);
	if (s_RetiredUiFriends.size() > 8) s_RetiredUiFriends.pop_front();
	s_UiFriendsGen = gen;
	return s_UiFriends;
}

static std::wstring LookupFriendName(const std::wstring& id)
{
	for (const auto& f : s_UiFriends)
		if (f.Id == id) return f.Name;
	return std::wstring();
}

// fm+0xa8 = TArray<FSheikPlayerAccount> (stride 0x2F0, Count +0xB0,
// Max +0xB4). FUN_1412CC940 scans it by CozmoId (+0x10) — it is the account
// store the invite broadcast path (FUN_141300030) merges from and that
// invite/party rows resolve through. Empty on the private backend, so every
// lookup returns nothing and rows render '?' with an invalid EAS block —
// IsOnSamePlatform then fails and Accept pops the cross-play GN-00-1 before
// FindParty ever runs. Populate engine-owned records for the local player,
// roster friends and pending inviters so native lookups succeed on their
// own. Returns 0 fail / 1 already-present / 2 appended. SEH leaf.
static int FmEnsureAccountLeaf(void* fm, const wchar_t* id, int idLen,
	const wchar_t* name, int nameLen)
{
	__try
	{
		struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
		struct Arr { uint8_t* Data; int32_t Count; int32_t Max; };
		auto* arr = reinterpret_cast<Arr*>(reinterpret_cast<uint8_t*>(fm) + 0xa8);
		if (!arr) return 0;
		for (int32_t i = 0; i < arr->Count; ++i)
		{
			uint8_t* base = arr->Data + (size_t)i * 0x2f0;
			auto* rec = reinterpret_cast<FSL*>(base + 0x10);
			if (rec->Data && rec->Count == idLen &&
				memcmp(rec->Data, id, sizeof(wchar_t) * (size_t)(idLen - 1)) == 0)
			{
				// Records first synthesized before the friends roster landed
				// carry the raw cozmo id as DevName/DisplayName - upgrade them
				// once the real name is known or rows render 'rv-uN' forever.
				if (name && nameLen > 1)
				{
					auto* dn = reinterpret_cast<FSL*>(base + 0x70);
					auto* en = reinterpret_cast<FSL*>(base + 0x98);
					const bool stale = !dn->Data || dn->Count <= 1 ||
						(dn->Count == idLen &&
						 memcmp(dn->Data, id, sizeof(wchar_t) * (size_t)(idLen - 1)) == 0);
					if (stale)
					{
						SetEngineFString(base + 0x70, name, nameLen);
						SetEngineFString(base + 0x98, name, nameLen);
						return 3;
					}
				}
				return 1;
			}
		}
		if (arr->Count >= arr->Max)
		{
			const int32_t newMax = arr->Max + 8;
			auto* nb = static_cast<uint8_t*>(EngineAlloc((size_t)newMax * 0x2f0));
			if (!nb) return 0;
			if (arr->Data && arr->Count > 0)
				memcpy(nb, arr->Data, (size_t)arr->Count * 0x2f0);
			memset(nb + (size_t)arr->Count * 0x2f0, 0,
				(size_t)(newMax - arr->Count) * 0x2f0);
			uint8_t* old = arr->Data;
			arr->Data = nb;
			arr->Max = newMax;
			if (old) EngineFree(old);
		}
		uint8_t* rec = arr->Data + (size_t)arr->Count * 0x2f0;
		memset(rec, 0, 0x2f0);
		const wchar_t* nm = (name && nameLen > 1) ? name : id;
		const int nmLen = (name && nameLen > 1) ? nameLen : idLen;
		SetEngineFString(rec + 0x10, id, idLen);   // CozmoId (lookup key)
		SetEngineFString(rec + 0x30, id, idLen);   // Cozmo.CozmoId
		SetEngineFString(rec + 0x40, id, idLen);   // Cozmo.EOSId
		SetEngineFString(rec + 0x50, id, idLen);   // Cozmo.EOSProductId
		SetEngineFString(rec + 0x60, id, idLen);   // Cozmo.DevId
		SetEngineFString(rec + 0x70, nm, nmLen);   // Cozmo.DevName
		rec[0x80] = 0;                              // EAS.Service = EOS
		SetEngineFString(rec + 0x88, id, idLen);   // EAS.AccountId
		SetEngineFString(rec + 0x98, nm, nmLen);   // EAS.DisplayName
		rec[0xB8] = 1;                              // EAS.bValid
		SetEngineFString(rec + 0x180, L"WIN", 4);  // Presence.CurrentPlatform
		rec[0x190] = 1;                             // Presence.bIsOnline
		rec[0x191] = 1;                             // Presence.bIsPlayingBeef
		rec[0x192] = 1;                             // Presence.Location = Frontend
		rec[0x193] = 1;                             // Presence.bValid
		arr->Count += 1;
		return 2;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// pm -> gi(+0x50) -> fm(+0xbd8) pointer chase, SEH leaf so callers can hold
// C++ objects without tripping C2712.
static void* FmFromPartyManagerLeaf(void* pm)
{
	__try
	{
		void* gi = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(pm) + 0x50);
		return gi ? *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(gi) + 0xbd8) : nullptr;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// USheikPartyManager::OnPartyPlayerJoined(__DelegateSignature) — SDK dump
// (SDK/Sheik_Classes.h) types its params as
// (FString PlayerId, FString MetaData, TArray<FMatchmakerPlayerAttribute> Attributes),
// broadcast via ProcessEvent to every bound listener with PlayerId as the
// engine's own UFunction-params FString at offset 0 of the params blob — a
// documented ABI, unlike Cozmo::Party::GetPartyMembers's native PartyMember
// record whose field layout is unresolved (see PARTY_TEAMS_HANDOFF.md).
// GetPartyMemberNames() resolves member display identity against the
// FriendsManager account array (fm+0xa8, FmEnsureAccountLeaf); a joiner with
// no record there is what produces the "shows local player instead of
// remote" roster corruption. Backfill the joiner's account the instant the
// engine hands us their real id, instead of polling an unknown struct.
static bool BackfillJoinedMemberLeaf(void* pm, void* parms, wchar_t* idOut, size_t idCap)
{
	__try
	{
		struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
		auto* id = reinterpret_cast<FSL*>(parms);
		if (!id->Data || id->Count <= 1) return false;
		if (s_LocalCozmoIdReady.load(std::memory_order_acquire) &&
			id->Count == s_LocalCozmoIdLen &&
			memcmp(id->Data, s_LocalCozmoIdBuf, sizeof(wchar_t) * (size_t)(id->Count - 1)) == 0)
			return false; // self-join echo, not a remote member
		void* fm = FmFromPartyManagerLeaf(pm);
		if (!fm) return false;
		wcsncpy_s(idOut, idCap, id->Data, static_cast<size_t>(id->Count - 1));
		return FmEnsureAccountLeaf(fm, id->Data, id->Count, nullptr, 0) == 2;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The live party manager, remembered between calls. FindLiveObject walks the whole
// object list (2M+ entries in a match); doing that every 2s was part of the
// "stutter every 2 seconds". The cached pointer is re-checked against its own
// GObjects slot (cheap), and a missing manager is searched for at most every 10s.
static USheikPartyManager* CachedPartyManager()
{
	static USheikPartyManager* s_Pm = nullptr;
	static int32_t s_Idx = -1;
	static ULONGLONG s_NextSearch = 0;
	auto& objs = UObject::GetGlobalObjects();
	if (s_Pm && s_Idx >= 0 && s_Idx < objs.Count() && objs.GetByIndex(s_Idx) == s_Pm)
		return s_Pm;
	s_Pm = nullptr;
	const ULONGLONG now = GetTickCount64();
	if (now < s_NextSearch) return nullptr;
	s_NextSearch = now + 10000;
	s_Pm = FindLiveObject<USheikPartyManager>();
	s_Idx = s_Pm ? s_Pm->InternalIndex : -1;
	return s_Pm;
}

// Game thread (LoadingHookDetour, 2s cadence). Keeps the FriendsManager
// account array populated for every id the native UI may resolve (the local
// player, every roster friend and every pending inviter) - party slots and invite
// popups resolve names through it.
static void EnsureFmAccounts()
{
	auto* pm = CachedPartyManager();
	if (!pm) return;
	void* fm = FmFromPartyManagerLeaf(pm);
	if (!fm) return;
	if (s_LocalCozmoIdReady.load(std::memory_order_acquire))
	{
		const std::wstring& gn = ResolvedGuestName();
		if (FmEnsureAccountLeaf(fm, s_LocalCozmoIdBuf, s_LocalCozmoIdLen,
			gn.c_str(), (int)gn.size() + 1) == 2)
			Say("FM account populated for local player");
	}
	for (const auto& f : UiRoster())
	{
		const int rc = FmEnsureAccountLeaf(fm, f.Id.c_str(), (int)f.Id.size() + 1,
			f.Name.empty() ? nullptr : f.Name.c_str(),
			(int)f.Name.size() + 1);
		if (rc == 2) Say("FM account populated for roster friend");
		else if (rc == 3) Say("FM account name upgraded for roster friend");
	}
	for (const auto& p : s_PendingInvites)
	{
		std::wstring n = LookupFriendName(p.From);
		const int rc = FmEnsureAccountLeaf(fm, p.From.c_str(), (int)p.From.size() + 1,
			n.empty() ? nullptr : n.c_str(), (int)n.size() + 1);
		if (rc == 2) Say("FM account populated for pending inviter");
		else if (rc == 3) Say("FM account name upgraded for pending inviter");
	}
}

// Builds one social entry pointing at the stable roster strings. Mirrors the
// full client's MakeMockEntry â€” DevName/EAS.DisplayName are the display-name
// candidates the widgets resolve, CozmoId is what InviteToCozmoParty sends
// back to the backend.
static FSheikPlayerSocialEntry MakeBackendFriendEntry(const FUiFriend& f)
{
	FSheikPlayerSocialEntry e{};
	e.CozmoId = FString(f.Id.c_str());
	e.Account.CozmoId = FString(f.Id.c_str());
	e.Account.Cozmo.CozmoId = FString(f.Id.c_str());
	e.Account.Cozmo.EOSId = FString(f.Id.c_str());
	e.Account.Cozmo.EOSProductId = FString(f.Id.c_str());
	e.Account.Cozmo.DevId = FString(f.Id.c_str());
	e.Account.Cozmo.DevName = FString(f.Name.c_str());
	e.Account.EAS.Service = ESheikPlatformService::EpicOnlineServices;
	e.Account.EAS.AccountId = FString(f.Id.c_str());
	e.Account.EAS.DisplayName = FString(f.Name.c_str());
	e.Account.EAS.bValid = true;
	// "WIN" is the platform-service string GetServicePlatformAsString()
	// returns for local Windows players; ResolveServiceToDisplay maps it
	// back to EpicOnlineServices. "PC" resolved to Unknown and tripped
	// the widget's IsOnSamePlatform cross-play gate (GN-00-1).
	e.Account.Presence.CurrentPlatform = FString(L"WIN");
	e.Account.Presence.bIsOnline = f.Online;
	e.Account.Presence.bIsPlayingBeef = f.Online;
	e.Account.Presence.Location = f.Online ? ESheikPresence::Frontend : ESheikPresence::Invalid;
	e.Account.Presence.bValid = true;
	e.bIsFriend = true;
	e.bIsBlocked = false;
	return e;
}

// Game thread only (called from LoadingHookDetour). Feeds the backend roster
// into every live WBP_Sheik_Social_Friends widget via OnGetSocialData â€”
// skipped per-widget if the game's own FriendsManager already has a list.
// Also fixes the local-player name header: without an EOS persona the game
// resolves it to the computer name, which made every same-PC instance show
// the same name.
//
// Cost: this runs on the game thread every 2s and walks the whole object list
// (2M+ entries in a match), so the per-object work must stay tiny. Objects are
// classified by a per-CLASS cache (plus a last-class memo in the loop) instead of
// building o->Class->GetName() for every object - that string per object was the
// "stutter every 2 seconds".
static int SocialWidgetKind(UClass* cls)
{
	// 0 = not a social widget, 1 PlayerOptions, 2 Friends, 3 ScreenSocialMenu, 4 LocalPlayerInfo
	static std::unordered_map<const void*, int> s_Kind;
	if (s_Kind.size() > 65536) s_Kind.clear(); // bound it (GC can free/reuse class memory)
	auto it = s_Kind.find(cls);
	if (it != s_Kind.end()) return it->second;
	const std::string cn = cls->GetName();
	const int kind = cn == "WBP_Sheik_Social_PlayerOptions_C"   ? 1 :
	                 cn == "WBP_Sheik_Social_Friends_C"         ? 2 :
	                 cn == "WBP_Sheik_ScreenSocialMenu_C"       ? 3 :
	                 cn == "WBP_Sheik_Social_LocalPlayerInfo_C" ? 4 : 0;
	s_Kind.emplace(cls, kind);
	return kind;
}

static void InjectBackendFriends()
{
	static UFunction* s_FnGetMgr = nullptr, * s_FnGetList = nullptr, * s_FnSocial = nullptr,
		* s_FnVis = nullptr, * s_FnCancel = nullptr, * s_FnCounters = nullptr,
		* s_FnBlockText = nullptr;
	if (!s_FnGetMgr) s_FnGetMgr = UObject::FindObject<UFunction>(
		"Function WBP_Sheik_Social_Friends.WBP_Sheik_Social_Friends_C.GetFriendsManager");
	if (!s_FnGetList) s_FnGetList = UObject::FindObject<UFunction>(
		"Function Sheik.SheikFriendsManager.GetFriendsList");
	if (!s_FnSocial) s_FnSocial = UObject::FindObject<UFunction>(
		"Function WBP_Sheik_Social_Friends.WBP_Sheik_Social_Friends_C.OnGetSocialData");
	if (!s_FnVis) s_FnVis = UObject::FindObject<UFunction>(
		"Function WBP_Sheik_Social_Friends.WBP_Sheik_Social_Friends_C.UpdateFriendsListVisibility");
	if (!s_FnCancel) s_FnCancel = UObject::FindObject<UFunction>(
		"Function WBP_Sheik_Social_Friends.WBP_Sheik_Social_Friends_C.FriendsCancelTestingFriendsList");
	if (!s_FnCounters) s_FnCounters = UObject::FindObject<UFunction>(
		"Function WBP_Sheik_Social_ActivePlayersNumbers.WBP_Sheik_Social_ActivePlayersNumbers_C.SetText");
	if (!s_FnBlockText) s_FnBlockText = UObject::FindObject<UFunction>(
		"Function UMG.TextBlock.SetText");

	// Local display name as an FText, built once via the engine's own
	// string->text conversion.
	static UKismetTextLibrary* s_TextLib = nullptr;
	static FText s_NameText{};
	static bool s_NameTextMade = false;
	if (!s_TextLib)
	{
		auto libs = UObject::FindObjects<UKismetTextLibrary>();
		if (!libs.empty() && libs.back()) s_TextLib = libs.back();
	}
	if (s_TextLib && !s_NameTextMade)
	{
		s_NameText = s_TextLib->Conv_StringToText(FString(ResolvedGuestName().c_str()));
		s_NameTextMade = true;
	}

	const std::list<FUiFriend>& roster = UiRoster();
	TArray<FSheikPlayerSocialEntry> entries;
	for (const FUiFriend& f : roster)
		entries.Add(MakeBackendFriendEntry(f));

	// Re-stamp pending incoming invites: the native OnCozmoPartyInviteReceived
	// delegate sets PartyInvitation on the rendered entry, and any later push
	// must not hand the widget a blank copy. Entries expire after 120s.
	if (!s_PendingInvites.empty())
	{
		const ULONGLONG now = GetTickCount64();
		for (auto it = s_PendingInvites.begin(); it != s_PendingInvites.end();)
		{
			if (now - it->AtMs > 120000)
			{
				s_RetiredStrings.push_back(std::move(it->From));
				s_RetiredStrings.push_back(std::move(it->Party));
				s_RetiredStrings.push_back(std::move(it->Ts));
				it = s_PendingInvites.erase(it);
				++s_PendingInvitesGen;
				continue;
			}
			for (int32_t i = 0; i < entries.Count(); ++i)
			{
				FSheikPlayerSocialEntry& e = entries[i];
				if (e.CozmoId.IsValid() && it->From == e.CozmoId.ToStringW())
				{
					e.PartyInvitation.FromPlayerID = FString(it->From.c_str());
					e.PartyInvitation.PartyId = FString(it->Party.c_str());
					e.PartyInvitation.Timestamp = FString(it->Ts.c_str());
				}
			}
			++it;
		}
		// Inviter not in the roster = no entry to stamp = invite can never
		// render. Native OnCozmoPartyInviteReceived ADDS a row for incoming
		// invites (the stored>roster check below already expects that), so
		// synthesize the same row. Buffers go through s_RetiredStrings - the
		// pushed FStrings borrow them.
		for (const auto& p : s_PendingInvites)
		{
			bool have = false;
			for (int32_t i = 0; i < entries.Count(); ++i)
				if (entries[i].CozmoId.IsValid() && p.From == entries[i].CozmoId.ToStringW())
					{ have = true; break; }
			if (have) continue;
			s_RetiredStrings.emplace_back(p.From);
			const wchar_t* idBuf = s_RetiredStrings.back().c_str();
			s_RetiredStrings.emplace_back(LookupFriendName(p.From));
			if (s_RetiredStrings.back().empty())
				s_RetiredStrings.back() = p.From;
			const wchar_t* nmBuf = s_RetiredStrings.back().c_str();
			FSheikPlayerSocialEntry e{};
			e.CozmoId = FString(idBuf);
			e.Account.CozmoId = FString(idBuf);
			e.Account.Cozmo.CozmoId = FString(idBuf);
			e.Account.Cozmo.EOSId = FString(idBuf);
			e.Account.Cozmo.EOSProductId = FString(idBuf);
			e.Account.Cozmo.DevId = FString(idBuf);
			e.Account.Cozmo.DevName = FString(nmBuf);
			e.Account.EAS.Service = ESheikPlatformService::EpicOnlineServices;
			e.Account.EAS.AccountId = FString(idBuf);
			e.Account.EAS.DisplayName = FString(nmBuf);
			e.Account.EAS.bValid = true;
			e.Account.Presence.CurrentPlatform = FString(L"WIN");
			e.Account.Presence.bIsOnline = true;
			e.Account.Presence.bIsPlayingBeef = true;
			e.Account.Presence.Location = ESheikPresence::Frontend;
			e.Account.Presence.bValid = true;
			e.bIsFriend = true;
			e.PartyInvitation.FromPlayerID = FString(p.From.c_str());
			e.PartyInvitation.PartyId = FString(p.Party.c_str());
			e.PartyInvitation.Timestamp = FString(p.Ts.c_str());
			entries.Add(e);
		}
		while (s_RetiredStrings.size() > 512) s_RetiredStrings.pop_front();
	}

	const int32_t nTotal = entries.Count();
	int32_t nOnline = 0;
	for (const FUiFriend& f : roster) if (f.Online) ++nOnline;

	// One-shot probe of the native invite/join gates per roster generation â€”
	// logs what the game's own validators resolve so the fix targets the real
	// gate instead of guessing.
	static uint64_t s_ProbeGen = 0;
	if (NativeDiagnosticsEnabled() && entries.Count() > 0 && s_UiFriendsGen != s_ProbeGen)
	{
		s_ProbeGen = s_UiFriendsGen;
		std::ostringstream pr;
		static UFunction* s_FnSvc = UObject::FindObject<UFunction>(
			"Function Sheik.SheikBlueprintStatics.GetServicePlatform");
		static UFunction* s_FnSvcStr = UObject::FindObject<UFunction>(
			"Function Sheik.SheikBlueprintStatics.GetServicePlatformAsString");
		static UFunction* s_FnPlat = UObject::FindObject<UFunction>(
			"Function Sheik.SheikBlueprintStatics.GetPlatform");
		static UFunction* s_FnPlatInfo = UObject::FindObject<UFunction>(
			"Function Sheik.SheikBlueprintStatics.GetPlatformAccountInfo");
		static UFunction* s_FnResolve = UObject::FindObject<UFunction>(
			"Function Sheik.SheikPlayerAccountsManager.ResolveServiceToDisplay");
		static UFunction* s_FnCanInvite = UObject::FindObject<UFunction>(
			"Function Sheik.SheikPartyManager.CanInviteToParty");
		static UFunction* s_FnCanJoin = UObject::FindObject<UFunction>(
			"Function Sheik.SheikPartyManager.CanJoinParty");
		USheikBlueprintStatics* bps = nullptr;
		for (USheikBlueprintStatics* b : UObject::FindObjects<USheikBlueprintStatics>())
			if (b) { bps = b; break; }
		pr << "svc=";
		if (bps && s_FnSvc)
		{
			struct { uint8_t R; } sp{};
			if (GuardedProcessEvent(bps, s_FnSvc, &sp)) pr << (int)sp.R; else pr << "ERR";
		}
		else pr << "no-fn";
		pr << " svcstr=";
		if (bps && s_FnSvcStr)
		{
			struct { FString R; } sp{};
			if (GuardedProcessEvent(bps, s_FnSvcStr, &sp) && sp.R.IsValid())
				pr << "'" << sp.R.ToString() << "'";
			else pr << "ERR";
		}
		else pr << "no-fn";
		pr << " plat=";
		if (bps && s_FnPlat)
		{
			struct { uint8_t R; } sp{};
			if (GuardedProcessEvent(bps, s_FnPlat, &sp)) pr << (int)sp.R; else pr << "ERR";
		}
		else pr << "no-fn";
		pr << " platinfo=";
		if (bps && s_FnPlatInfo)
		{
			uint8_t plat = 0xFF, svc = 0xFF; FString pid, pname, eosid, prodid;
			struct { uint8_t* P; uint8_t* S; FString* I; FString* N; FString* E; FString* PR; } pp{
				&plat, &svc, &pid, &pname, &eosid, &prodid };
			if (GuardedProcessEvent(bps, s_FnPlatInfo, &pp))
				pr << "plat=" << (int)plat << " svc=" << (int)svc
				<< " id='" << (pid.IsValid() ? pid.ToString() : "?") << "'"
				<< " name='" << (pname.IsValid() ? pname.ToString() : "?") << "'"
				<< " eos='" << (eosid.IsValid() ? eosid.ToString() : "?") << "'"
				<< " prod='" << (prodid.IsValid() ? prodid.ToString() : "?") << "'";
			else pr << "ERR";
		}
		else pr << "no-fn";
		if (USheikPlayerAccountsManager* am = FindLiveObject<USheikPlayerAccountsManager>())
		{
			pr << " resolve=";
			if (s_FnResolve)
			{
				struct { FSheikPlayerSocialEntry E; uint8_t R; } rp{};
				rp.E = entries[0];
				if (GuardedProcessEvent(am, s_FnResolve, &rp)) pr << (int)rp.R; else pr << "ERR";
			}
			else pr << "no-fn";
		}
		if (USheikPartyManager* pm = FindLiveObject<USheikPartyManager>())
		{
			if (s_FnCanInvite)
			{
				struct { FSheikPlayerAccount A; bool R; } ip{};
				ip.A = entries[0].Account;
				pr << " caninvite=";
				if (GuardedProcessEvent(pm, s_FnCanInvite, &ip)) pr << (ip.R ? "1" : "0"); else pr << "ERR";
			}
			else pr << " caninvite=no-fn";
			if (s_FnCanJoin)
			{
				struct { FSheikPlayerAccount A; bool R; } jp{};
				jp.A = entries[0].Account;
				pr << " canjoin=";
				if (GuardedProcessEvent(pm, s_FnCanJoin, &jp)) pr << (jp.R ? "1" : "0"); else pr << "ERR";
			}
		}
		Say(std::string("INVITEPROBE ") + pr.str());
	}

	auto& objs = UObject::GetGlobalObjects();
	UClass* lastCls = nullptr;   // neighbouring objects often share a class -
	int lastKind = 0;            // skip even the hash lookup for runs of them
	for (int32_t oi = 0; oi < objs.Count(); ++oi)
	{
		UObject* o = objs.GetByIndex(oi);
		if (!o || !o->Class) continue;
		if (o->Class != lastCls) { lastCls = o->Class; lastKind = SocialWidgetKind(lastCls); }
		const int kind = lastKind;
		if (kind == 0) continue;
		if (kind == 1)
		{
			// The options widget holds a copy of the selected entry; probe its
			// own verdict so we see exactly what the Invite click evaluates.
			static UFunction* s_FnSamePlat = UObject::FindObject<UFunction>(
				"Function WBP_Sheik_Social_PlayerOptions.WBP_Sheik_Social_PlayerOptions_C.IsOnSamePlatform");
			static uintptr_t s_ProbedOpts = 0;
			if (s_FnSamePlat && (uintptr_t)o != s_ProbedOpts)
			{
				s_ProbedOpts = (uintptr_t)o;
				struct { bool Out; } sp{};
				bool ok = GuardedProcessEvent(o, s_FnSamePlat, &sp);
				auto* ow = reinterpret_cast<UWBP_Sheik_Social_PlayerOptions_C*>(o);
				const FString& dn = ow->PlayerSocialEntry.Account.EAS.DisplayName;
				Say(std::string("INVITEPROBE options widget: IsOnSamePlatform=") +
					(ok ? (sp.Out ? "1" : "0") : "ERR") +
					" entry='" + (dn.IsValid() ? dn.ToString() : "?") +
					"' svc=" + std::to_string((int)ow->PlayerSocialEntry.Account.EAS.Service) +
					" easvalid=" + std::to_string(ow->PlayerSocialEntry.Account.EAS.bValid ? 1 : 0));
			}
			continue;
		}
		if (kind == 2)
		{
			// Native-first gate: if the game's own FriendsManager already holds a list that has EVERY
			// friend the backend knows, let it render natively. The native list is loaded once at login
			// and never refreshed, so a friend added later was missing until both players restarted
			// their games (owner report 2026-10-30) - then our roster is pushed instead, which is live.
			if (s_FnGetMgr && s_FnGetList)
			{
				struct { class USheikFriendsManager* Mgr; } gm{};
				if (GuardedProcessEvent(o, s_FnGetMgr, &gm) && gm.Mgr)
				{
					struct { TArray<struct FSheikPlayerAccount> List; } fl{};
					if (GuardedProcessEvent(gm.Mgr, s_FnGetList, &fl) && fl.List.Count() > 0 &&
						fl.List.Count() >= (int32_t)roster.size())
						continue;
					if (fl.List.Count() > 0)
					{
						static int32_t s_SaidShort = -1;
						if (s_SaidShort != (int32_t)roster.size())
						{
							s_SaidShort = (int32_t)roster.size();
							Say("Friends: the game's own list has " + std::to_string(fl.List.Count()) + " of " +
								std::to_string(roster.size()) + " friends - showing the live roster instead");
						}
					}
				}
			}
			if (s_FnCancel)
			{
				struct { FString A, B, C, D; } cp{ FString(L""), FString(L""), FString(L""), FString(L"") };
				GuardedProcessEvent(o, s_FnCancel, &cp);
			}
			auto* wgt = reinterpret_cast<UWBP_Sheik_Social_Friends_C*>(o);
			if (wgt->TestingFriends)
			{
				wgt->TestingFriends = false;
				wgt->TestFriendsArray = TArray<FSheikPlayerSocialEntry>();
			}
			// Push only when needed: roster changed, this widget instance is
			// new, or the widget's stored list no longer matches the roster
			// (its own UpdateFriends re-queries the empty FriendsManager and
			// clears the list). Blindly re-pushing hands the widget fresh
			// entries with blank PartyInvitation/PartyMember, erasing state
			// the native delegates stamped.
			static std::unordered_map<uintptr_t, uint64_t> s_PushedGen;
			static std::unordered_map<uintptr_t, uint64_t> s_PushedInvGen;
			if (s_PushedGen.size() > 64) { s_PushedGen.clear(); s_PushedInvGen.clear(); }
			bool needPush = s_PushedGen[(uintptr_t)o] != s_UiFriendsGen ||
				s_PushedInvGen[(uintptr_t)o] != s_PendingInvitesGen;
			auto* plist = wgt->PlayerList;
			if (!needPush && plist)
			{
				auto& stored = plist->PlayerSocialEntries;
				// Fewer stored than roster = native clear → re-push. More
				// stored than roster = native added rows (e.g. incoming-invite
				// entries) → leave them alone.
				if (stored.Count() < nTotal) needPush = true;
				else
				{
					for (const FUiFriend& f : roster)
					{
						const std::string fid(f.Id.begin(), f.Id.end());
						bool found = false;
						for (int32_t i = 0; i < stored.Count(); ++i)
							if (stored[i].CozmoId.IsValid() &&
								stored[i].CozmoId.ToString() == fid) { found = true; break; }
						if (!found) { needPush = true; break; }
					}
				}
			}
			else if (!needPush && !plist) needPush = true;
			if (needPush)
			{
				s_PushedGen[(uintptr_t)o] = s_UiFriendsGen;
				s_PushedInvGen[(uintptr_t)o] = s_PendingInvitesGen;
				// Preserve native invite/member state: copy the fields the
				// delegates set on the stored entries into the fresh copies
				// via stable patch-side buffers (same model as the roster).
				static std::deque<std::wstring> s_PreserveBufs;
				if (plist && plist->PlayerSocialEntries.Data())
				{
					auto& stored = plist->PlayerSocialEntries;
					for (int32_t i = 0; i < entries.Count(); ++i)
					{
						FSheikPlayerSocialEntry& e = entries[i];
						if (!e.CozmoId.IsValid()) continue;
						const std::string eid = e.CozmoId.ToString();
						for (int32_t j = 0; j < stored.Count(); ++j)
						{
							const FSheikPlayerSocialEntry& se = stored[j];
							if (!se.CozmoId.IsValid() || se.CozmoId.ToString() != eid) continue;
							auto stamp = [&](FString& dst, const FString& src)
							{
								if (!src.IsValid() || src.Count() <= 1) return;
								s_PreserveBufs.emplace_back(src.ToStringW());
								dst = FString(s_PreserveBufs.back().c_str());
							};
							// Only carry invite fields while a live pending
							// invite backs them - an expired one must not
							// resurrect on the row forever.
							bool liveInv = false;
							for (const auto& p : s_PendingInvites)
								if (p.From == e.CozmoId.ToStringW()) { liveInv = true; break; }
							if (liveInv)
							{
								stamp(e.PartyInvitation.FromPlayerID, se.PartyInvitation.FromPlayerID);
								stamp(e.PartyInvitation.PartyId, se.PartyInvitation.PartyId);
								stamp(e.PartyInvitation.Timestamp, se.PartyInvitation.Timestamp);
							}
							stamp(e.PartyMember.PlayerId, se.PartyMember.PlayerId);
							stamp(e.PartyMember.Team, se.PartyMember.Team);
							break;
						}
					}
					while (s_PreserveBufs.size() > 256) s_PreserveBufs.pop_front();
				}
			}
			if (needPush && s_FnSocial)
			{
				struct { TArray<FSheikPlayerSocialEntry> SocialEntries; bool bWasSuccessful; } sp{};
				sp.SocialEntries = entries;
				sp.bWasSuccessful = true;
				GuardedProcessEvent(o, s_FnSocial, &sp);
			}
			if (needPush && s_FnVis)
			{
				struct { bool HasFriends; } vp{ nTotal > 0 };
				GuardedProcessEvent(o, s_FnVis, &vp);
			}
			static int s_LastInjected = -1;
			if (needPush && nTotal != s_LastInjected)
			{
				s_LastInjected = nTotal;
				Say("Added " + std::to_string(nTotal) +
					" backend friends into social widget 0x" +
					(std::ostringstream() << std::hex << (uintptr_t)o).str());
			}
		}
		else if (kind == 3)
		{
			auto* scr = reinterpret_cast<UWBP_Sheik_ScreenSocialMenu_C*>(o);
			if (scr->ActivePlayers && s_FnCounters)
			{
				struct { int32_t Playing, Online, Total, Pad; } p{ nOnline, nOnline, nTotal, 0 };
				auto flags = s_FnCounters->FunctionFlags;
				GuardedProcessEvent(scr->ActivePlayers, s_FnCounters, &p);
				s_FnCounters->FunctionFlags = flags;
			}
		}
		else if (kind == 4)
		{
			auto* li = reinterpret_cast<UWBP_Sheik_Social_LocalPlayerInfo_C*>(o);
			if (li->PlayerUsername && s_NameTextMade && s_FnBlockText)
			{
				struct { FText InText; } tp{ s_NameText };
				GuardedProcessEvent(li->PlayerUsername, s_FnBlockText, &tp);
			}
		}
	}
}

// ---------------------------------------------------------------------------
// Backend friend fetch â€” the DLL has no Cozmo REST handle, so it runs its own
// guest auth + /friends/get-friends over WinHTTP on a worker thread. The
// roster feeds InjectBackendFriends() on the game thread.
// ---------------------------------------------------------------------------
static bool HttpPostJson(const std::wstring& host, INTERNET_PORT port, bool secure, const std::wstring& path,
	const std::string& body, const std::wstring& auth, std::string& out)
{
	bool ok = false;
	out.clear();
	HINTERNET hSession = WinHttpOpen(L"RVPatch/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
		WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!hSession) return false;
	HINTERNET hConn = WinHttpConnect(hSession, host.c_str(), port, 0);
	if (!hConn) { WinHttpCloseHandle(hSession); return false; }
	// https backend (a proxy): TLS - the login token in the Authorization header must never go out
	// in clear text.
	HINTERNET hReq = WinHttpOpenRequest(hConn, L"POST", path.c_str(), nullptr,
		WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
	if (hReq)
	{
		std::wstring headers = L"Content-Type: application/json\r\n";
		if (!auth.empty()) headers += L"Authorization: Token " + auth + L"\r\n";
		if (WinHttpSendRequest(hReq, headers.c_str(), (DWORD)headers.size(),
			(LPVOID)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0) &&
			WinHttpReceiveResponse(hReq, nullptr))
		{
			DWORD dw = 0;
			while (WinHttpQueryDataAvailable(hReq, &dw) && dw)
			{
				size_t old = out.size();
				out.resize(old + dw);
				DWORD rd = 0;
				if (!WinHttpReadData(hReq, &out[old], dw, &rd)) break;
				out.resize(old + rd);
			}
			ok = true;
		}
		WinHttpCloseHandle(hReq);
	}
	WinHttpCloseHandle(hConn);
	WinHttpCloseHandle(hSession);
	return ok;
}

static std::string JsonStringValue(const std::string& src, const std::string& key, size_t from)
{
	const std::string needle = "\"" + key + "\":\"";
	size_t p = src.find(needle, from);
	if (p == std::string::npos) return std::string();
	p += needle.size();
	size_t e = src.find('"', p);
	return e == std::string::npos ? std::string() : src.substr(p, e - p);
}

// Backend host/port/TLS from BackendBaseUrl() ("http[s]://host[:port][/...]"). An https address
// (https://your.backend.host) is TLS on 443 unless a port is given - it used to become plain http on
// port 80, so the friends login sent its token unencrypted.
static void BackendHostPort(std::wstring& host, INTERNET_PORT& port, bool& secure)
{
	const std::wstring& url = BackendBaseUrl();
	secure = _wcsnicmp(url.c_str(), L"https://", 8) == 0;
	size_t p = url.find(L"://");
	std::wstring rest = p == std::wstring::npos ? url : url.substr(p + 3);
	size_t slash = rest.find(L'/');
	std::wstring hostport = slash == std::wstring::npos ? rest : rest.substr(0, slash);
	size_t colon = hostport.find(L':');
	host = colon == std::wstring::npos ? hostport : hostport.substr(0, colon);
	port = colon == std::wstring::npos ? (secure ? (INTERNET_PORT)443 : (INTERNET_PORT)80)
		: (INTERNET_PORT)_wtoi(hostport.substr(colon + 1).c_str());
}

// The same authenticate-guest body the game's own login sends.
static std::string GuestAuthBody()
{
	const std::string name = GuestNameUtf8();
	const std::wstring authNameW = GuestAuthName(ResolvedGuestName());
	const std::string authName(authNameW.begin(), authNameW.end());
	return "{\"guest_id\":\"" + name + "\",\"guest_name\":\"" + authName + "\"}";
}

// A failed backend login is logged once per distinct reason (the log keeps
// lines with "error"/"could not"), and once more when it works again.
static std::mutex s_AuthProblemMx;
static std::string s_LastAuthProblem;
static void LogAuthProblem(const std::string& msg)
{
	std::lock_guard<std::mutex> lk(s_AuthProblemMx);
	if (msg == s_LastAuthProblem) return;
	s_LastAuthProblem = msg;
	RVLog::Line("AUTH", msg);
}
static void LogAuthOk()
{
	std::lock_guard<std::mutex> lk(s_AuthProblemMx);
	if (s_LastAuthProblem.empty()) return;
	s_LastAuthProblem.clear();
	RVLog::Line("AUTH", "Backend login ok again after an earlier error");
}

// One login attempt outside the game's own (which only reports "request
// sent"): turns a silent "doesn't connect" into a logged reason.
// 1 = ok, 0 = refused, -1 = backend unreachable.
static int CheckBackendLogin(std::string* token)
{
	std::wstring host; INTERNET_PORT port = 0; bool secure = false;
	BackendHostPort(host, port, secure);
	std::string resp;
	if (!HttpPostJson(host, port, secure, L"/accounts/authenticate-guest", GuestAuthBody(), L"", resp))
	{
		LogAuthProblem("Backend login failed: could not reach the backend at " +
			std::string(host.begin(), host.end()) + ":" + std::to_string(port));
		return -1;
	}
	const std::string tk = JsonStringValue(resp, "token", 0);
	if (tk.empty())
	{
		const std::string why = JsonStringValue(resp, "error", 0);
		LogAuthProblem("Backend login error (refused): " + (why.empty() ? resp.substr(0, 200) : why));
		return 0;
	}
	LogAuthOk();
	if (token) *token = tk;
	return 1;
}

// Background check while the game's own login hasn't completed - never on the
// game thread (blocking HTTP).
static std::atomic<bool> s_LoginCheckRunning{ false };
static void CheckBackendLoginAsync()
{
	if (s_LoginCheckRunning.exchange(true)) return;
	std::thread([] { CheckBackendLogin(nullptr); s_LoginCheckRunning.store(false); }).detach();
}

// Set by the launcher (bridge "RETRYAUTH") once it has (re)connected and
// linked this PC: retry the game's login now instead of on the slow cadence.
std::atomic<bool> g_RvAuthRetryNow{ false };

static void FetchFriendsWorker()
{
	std::wstring host; INTERNET_PORT port = 0; bool secure = false;
	BackendHostPort(host, port, secure);
	const std::string authBody = GuestAuthBody();

	// Reuse the session token instead of re-authing every cycle: each
	// authenticate-guest mints a session (and the backend treats an auth from
	// a dead session as a relaunch). Only re-auth when the token is absent or
	// the friends fetch comes back without a roster (expired session -> 401).
	std::string token;
	for (;;)
	{
		for (int attempt = 0; attempt < 2; ++attempt)
		{
			if (token.empty())
			{
				// Same request as the game's own login; a refusal or an
				// unreachable backend is logged with its reason.
				if (CheckBackendLogin(&token) != 1) break;
			}
			std::string friendsResp;
			std::wstring authW(token.begin(), token.end());
			if (!HttpPostJson(host, port, secure, L"/friends/get-friends", "{}", authW, friendsResp))
				break;
			if (friendsResp.find("\"friends\"") == std::string::npos)
			{
				token.clear(); // session expired - re-auth once, then bail
				continue;
			}
			{
					std::vector<FUiFriend> next;
					size_t seg = friendsResp.find("\"friends\"");
					size_t bound = friendsResp.find("\"sent_requests\"", seg == std::string::npos ? 0 : seg);
					size_t cur = seg == std::string::npos ? std::string::npos : seg;
					while (cur != std::string::npos && cur < bound)
					{
						const std::string cid = JsonStringValue(friendsResp, "cozmo_id", cur);
						if (cid.empty()) break;
						size_t cidPos = friendsResp.find(cid, cur);
						// A friend with no username still lists - fall back to
						// the cozmo id rather than dropping the rest of the roster.
						std::string uname = JsonStringValue(friendsResp, "username", cidPos);
						if (uname.empty()) uname = cid;
						FUiFriend f;
						f.Id.assign(cid.begin(), cid.end());
						f.Name.assign(uname.begin(), uname.end());
						f.Online = true; // backend friend objects carry no presence; friends are invitable
						next.push_back(std::move(f));
						cur = friendsResp.find("\"cozmo_id\"", cidPos + cid.size());
					}
					bool changed = false;
					const size_t nFriends = next.size();
					{
						std::lock_guard<std::mutex> lk(s_FriendsMutex);
						if (next.size() != s_BackendFriends.size()) changed = true;
						else for (size_t i = 0; i < next.size(); ++i)
							if (next[i].Id != s_BackendFriends[i].Id) { changed = true; break; }
						if (changed) s_BackendFriends = std::move(next);
					}
					if (changed)
					{
						s_FriendsGen.fetch_add(1);
						Say("Backend friend roster refreshed: " + std::to_string(nFriends) + " friends");
					}
			}
			break; // roster fetched - done for this cycle
		}
		for (int i = 0; i < 150; ++i) Sleep(100); // ~15s between refreshes
	}
}

static void EnsureFriendsFetchStarted()
{
	static bool s_Started = false;
	if (s_Started) return;
	s_Started = true;
	std::thread(FetchFriendsWorker).detach();
}

typedef void(__thiscall* ProcessEventFn)(UObject*, UFunction*, void*);
static ProcessEventFn g_OrigProcessEvent = nullptr;

// ---------------------------------------------------------------------------
// HUD watch + party-state dump (GN-00-1 diagnosis).
//
// The top-left in-match badge a wrongly-partied solo client draws is
// WBP_Sheik_TeammateInfo_Playground â€” a GameInstance-owned widget that
// survives travel. This scan logs every teammate/party/HUD/mode widget the
// moment it appears or changes visibility (ESlateVisibility byte at UWidget
// +0xC3: 0=Visible 1=Collapsed 2=Hidden 3/4=HitTest) and dumps the REAL
// party-manager state at that instant, so a live repro shows what the native
// managers believed when the badge spawned â€” and whether the create_party
// reject above kept it away entirely.
// ---------------------------------------------------------------------------
static int CallPartyBool(USheikPartyManager* pm, UFunction* f)
{
	__try
	{
		struct { bool ReturnValue; } p{};
		g_OrigProcessEvent(pm, f, &p);
		return p.ReturnValue ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
}

static int GetPartyMemberNamesInto(USheikPartyManager* pm, UFunction* f,
                                   wchar_t* buf, int bufChars)
{
	__try
	{
		struct { TArray<FString> ReturnValue; } p{};
		buf[0] = 0;
		g_OrigProcessEvent(pm, f, &p);
		int used = 0;
		for (int32_t i = 0; i < p.ReturnValue.Count(); ++i)
		{
			const FString& s = p.ReturnValue[i];
			if (!s.Data() || s.Count() <= 1) continue;
			const int n = s.Count() - 1;
			if (used + n + 2 > bufChars) break;
			if (used) buf[used++] = L',';
			memcpy(buf + used, s.Data(), sizeof(wchar_t) * n);
			used += n;
			buf[used] = 0;
		}
		return used;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static int CallPartyMemberCount(USheikPartyManager* pm, UFunction* f)
{
	__try
	{
		struct { TArray<FString> ReturnValue; } p{};
		g_OrigProcessEvent(pm, f, &p);
		return p.ReturnValue.Count();
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// POD-only: calls Cozmo.dll party exports under SEH. Returns 1 if Cozmo.dll
// is loaded, 0 if missing, -1 on fault. wstrings are narrow-copied into out bufs.
static int ProbeCozmoDll(int* inV, int* ldV, wchar_t* pid, size_t pidCap,
                         wchar_t* lid, size_t lidCap)
{
	typedef bool(__cdecl* CozBoolFn)();
	typedef const wchar_t*(__cdecl* CozStrFn)();
	HMODULE cozmo = GetModuleHandleW(L"Cozmo.dll");
	if (!cozmo) return 0;
	CozBoolFn isIn = (CozBoolFn)GetProcAddress(cozmo, "?IsInParty@Party@Cozmo@@YA_NXZ");
	CozBoolFn isLeader = (CozBoolFn)GetProcAddress(cozmo, "?IsPartyLeader@Party@Cozmo@@YA_NXZ");
	CozStrFn partyId = (CozStrFn)GetProcAddress(cozmo, "?GetPartyID@Party@Cozmo@@YAPEB_WXZ");
	CozStrFn leaderId = (CozStrFn)GetProcAddress(cozmo, "?GetPartyLeaderId@Party@Cozmo@@YAPEB_WXZ");
	__try
	{
		if (isIn) *inV = isIn() ? 1 : 0;
		if (isLeader) *ldV = isLeader() ? 1 : 0;
		if (partyId) { const wchar_t* p = partyId(); if (p) wcsncpy_s(pid, pidCap, p, _TRUNCATE); }
		if (leaderId) { const wchar_t* p = leaderId(); if (p) wcsncpy_s(lid, lidCap, p, _TRUNCATE); }
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	return 1;
}

// POD-only under SEH: reads cozmo.dll matchmaking globals by RVA
// (CozmoAnalysis @ imagebase 0x180000000):
//   +0x407050 sPendingMatchmakingTicketId  std::wstring (ptr/buf,+0x10 len,+0x18 cap)
//   +0x42afc8 GameClient::Init-registered matchmaking-updated callback fn ptr
//   +0x42b124 async-dispatch queue flag (nonzero skips the AsyncTask enqueue)
//   +0x42b198/+0x42b1a0 AsyncTask queue tail/head (pair-slots)
static void ReadCozmoMatchGlobals(char* out, size_t cap)
{
	HMODULE cozmo = GetModuleHandleW(L"Cozmo.dll");
	if (!cozmo) { snprintf(out, cap, " cozmo.dll not loaded"); return; }
	uint8_t* base = reinterpret_cast<uint8_t*>(cozmo);
	uintptr_t cb = 0, qflag = 0, qtail = 0, qhead = 0, wsize = 0, wcap = 0;
	wchar_t pend[96]; pend[0] = 0;
	__try
	{
		cb    = *reinterpret_cast<uintptr_t*>(base + 0x42afc8);
		qflag = *reinterpret_cast<uintptr_t*>(base + 0x42b124);
		qtail = *reinterpret_cast<uintptr_t*>(base + 0x42b198);
		qhead = *reinterpret_cast<uintptr_t*>(base + 0x42b1a0);
		wsize = *reinterpret_cast<uintptr_t*>(base + 0x407060);
		wcap  = *reinterpret_cast<uintptr_t*>(base + 0x407068);
		const wchar_t* wbuf = (wcap > 7)
			? *reinterpret_cast<const wchar_t**>(base + 0x407050)
			: reinterpret_cast<const wchar_t*>(base + 0x407050);
		if (wbuf && wsize && wsize < 96)
		{
			wcsncpy_s(pend, 96, wbuf, wsize);
			pend[wsize] = 0;
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { snprintf(out, cap, " cozmo-read fault"); return; }
	char narrow[96];
	int ni = 0;
	for (const wchar_t* p = pend; *p && ni < 95; ++p) narrow[ni++] = (*p < 128) ? (char)*p : '?';
	narrow[ni] = 0;
	snprintf(out, cap,
		" pend='%s' cb=%llx qflag=%llx qdepth=%lld",
		narrow, (unsigned long long)cb, (unsigned long long)(qflag & 0xff),
		(long long)(qtail - qhead) / 2);
}

// The Play button says "Waiting On Party Leader" until the menu screen hears the party screen's own
// LocalPlayerIsPartyLeaderOrSolo event. After a kick (or any leave) that event is sent from the party screen's
// OnPartyPlayerLeft - the one our fault guard sometimes has to skip - so a kicked player could sit on "Waiting
// On Party Leader" in a party of their own (local test 2026-10-30). When this player BECOMES leader, the event
// is sent again here, then the button's own setup re-runs.
static void NotifyLeaderOrSolo()
{
	int sent = 0;
	auto& objs = UObject::GetGlobalObjects();
	for (int32_t i = 0; i < objs.Count(); ++i)
	{
		UObject* o = objs.GetByIndex(i);
		if (!o || !o->Class || o->Class->GetName() != "WBP_Sheik_ScreenLandingPage_C") continue;
		if (o->GetName().find("Default__") != std::string::npos) continue;
		UFunction* fn = nullptr;
		for (UStruct* s = o->Class; s && !fn; s = s->SuperField)
			for (UField* c = s->Children; c; c = c->Next)
				if (c->GetName().find("LocalPlayerIsPartyLeaderOrSolo") != std::string::npos) { fn = static_cast<UFunction*>(c); break; }
		if (!fn) continue;
		if (fn->ParmsSize > 16) { Say("leader-ui: LocalPlayerIsPartyLeaderOrSolo takes " + std::to_string(fn->ParmsSize) + " bytes - not sent"); continue; }
		unsigned char params[16] = {};
		params[0] = 1;   // true: leader (or solo) - the event's one bool
		if (GuardedProcessEvent(o, fn, params)) ++sent;
	}
	RefreshModeCard();
	Say("leader-ui: now party leader - told " + std::to_string(sent) + " menu screen(s) and re-set the Play button");
}

static void DumpPartyState(const char* why)
{
	// Cozmo.dll internal state - the source of truth for the StartMatchmaking
	// gate (exe+0x140c3c720 calls Cozmo::Party::IsPartyLeader directly).
	{
		int inV = -1, ldV = -1;
		wchar_t pid[128] = {}, lid[128] = {};
		const int probe = ProbeCozmoDll(&inV, &ldV, pid, 128, lid, 128);
		if (probe > 0)
		{
			std::string pids, lids;
			for (const wchar_t* p = pid; *p; ++p) pids += (*p < 128) ? (char)*p : '?';
			for (const wchar_t* p = lid; *p; ++p) lids += (*p < 128) ? (char)*p : '?';
			Say(std::string("PARTYSTATE cozmo.dll: InParty=") + std::to_string(inV) +
				" IsLeader=" + std::to_string(ldV) +
				" PartyID='" + pids + "'" +
				" LeaderID='" + lids + "'");
		}
	}
	USheikPartyManager* pm = FindLiveObject<USheikPartyManager>();
	if (!pm) { Say(std::string("PARTYSTATE ") + why + ": no USheikPartyManager"); return; }
	auto Bool = [&](const char* fnName) -> int
	{
		UFunction* f = UObject::FindObject<UFunction>(
			(std::string("Function Sheik.SheikPartyManager.") + fnName).c_str());
		return (f && g_OrigProcessEvent) ? CallPartyBool(pm, f) : -1;
	};
	std::string members;
	std::string localId;
	int memberCount = -1;
	bool selfInMembers = false;
	if (s_LocalCozmoIdReady.load(std::memory_order_acquire))
		for (int32_t i = 0; i + 1 < s_LocalCozmoIdLen; ++i)
			localId += (s_LocalCozmoIdBuf[i] >= 32 && s_LocalCozmoIdBuf[i] < 127)
				? static_cast<char>(s_LocalCozmoIdBuf[i]) : '?';
	if (UFunction* f = UObject::FindObject<UFunction>(
			"Function Sheik.SheikPartyManager.GetPartyMemberNames"))
	{
		wchar_t buf[512];
		const int n = GetPartyMemberNamesInto(pm, f, buf, 512);
		memberCount = CallPartyMemberCount(pm, f);
		if (n > 0) members.assign(buf, buf + n);
		else if (n < 0) members = "<fault>";
		if (!localId.empty())
		{
			std::wstring want(localId.begin(), localId.end());
			selfInMembers = members.size() >= want.size() &&
				std::string(members.begin(), members.end())
					.find(localId) != std::string::npos;
		}
	}
	// One-shot: dump the native entry RVA of every UFunction in the
	// party/lobby/team pipeline so Ghidra can decompile the exact code the
	// game runs (avoids stale hardcoded addresses drifting between builds).
	static bool s_DumpedFuncPtrs = false;
	if (!s_DumpedFuncPtrs)
	{
		s_DumpedFuncPtrs = true;
		const uintptr_t exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
		static const char* kFnList[] = {
			"Function Sheik.SheikMainMenu.SetupPartyActors",
			"Function Sheik.SheikPartyManager.GetLoadoutFromAttributes",
			"Function Sheik.SheikPartyManager.UpdatePlayerAttributeData",
			"Function Sheik.SheikPartyManager.GetLocalPlayerAttributeData",
			"Function Sheik.SheikPlayerAccountsManager.QueryPartyMemberAccountData",
			"Function Sheik.SheikUIActorCustomizer.SetBaseLoadout",
			"Function Sheik.SheikUIActorCustomizer.UpdateModel",
			"Function Sheik.SheikUIActorCustomizer.SetModelVisible",
			"Function Sheik.SheikPlayerControllerCommon.ExecAssignTeams",
			"Function Sheik.SheikPlayerControllerCommon.ExecLeaveTeam",
			"Function Sheik.SheikPlayerControllerCommon.ExecStartBR",
			"Function Sheik.SheikPlayerControllerCommon.ExecStartFromMD",
			"Function Sheik.SheikGameInstance.ExecLeaveTeamParty",
		};
		for (const char* fnName : kFnList)
		{
			if (UFunction* fn = UObject::FindObject<UFunction>(fnName))
			{
				// Func lives at +0xD8 in this build (SDK says 0xC8 - stale;
				// verified live: ExecAssignTeams@+D8 == thunk 0x1414E7950).
				void* func = *reinterpret_cast<void**>(
					reinterpret_cast<char*>(fn) + 0xD8);
				char buf[192];
				sprintf_s(buf, "FUNCPTR %s Func=%p RVA=0x%llX", fnName, func,
					reinterpret_cast<uintptr_t>(func) - exeBase);
				Say(buf);
			}
			else
				Say(std::string("FUNCPTR ") + fnName + " <unresolved>");
		}
	}
	// Became leader since the last look (kicked, left, party re-made): the Play button has to hear it.
	{
		static int s_WasLeader = -1;
		const int leaderNow = Bool("IsLocalPlayerPartyLeader");
		if (leaderNow == 1 && s_WasLeader == 0) NotifyLeaderOrSolo();
		if (leaderNow >= 0) s_WasLeader = leaderNow;
	}
	Say(std::string("PARTYSTATE ") + why +
		": LocalId='" + (localId.empty() ? std::string("<uncommitted>") : localId) + "'" +
		": CozmoParty=" + std::to_string(Bool("HasCozmoParty")) +
		" EOSParty=" + std::to_string(Bool("HasEOSParty")) +
		" PlatformParty=" + std::to_string(Bool("HasPlatformParty")) +
		" EOSLobby=" + std::to_string(Bool("IsInEOSLobby")) +
		" Leader=" + std::to_string(Bool("IsLocalPlayerPartyLeader")) +
		" PartyFull=" + std::to_string(Bool("IsPartyFull")) +
		" AttemptingMM=" + std::to_string(Bool("IsAttemptingMatchmaking")) +
		" MemberCount=" + std::to_string(memberCount) +
		" SelfInMembers=" + std::to_string(selfInMembers ? 1 : 0) +
		" Members=[" + members + "]" +
		" LeaderHookCalls=" + std::to_string(s_LeaderCalls.load(std::memory_order_relaxed)) +
		" LeaderHookLast=" + std::to_string(s_LeaderLast.load(std::memory_order_relaxed)));

	// The Play ubergraph ANDs leader-or-solo with current-config validity and
	// matchmaking state. Log the values it actually saw at this press: the
	// selected config name, IsInMatchmaking, and the same leader check.
	// LiveMatchmakingCallbacks(), not FindLiveObject: the latter hands back the class DEFAULT
	// object, whose CurrentMatchConfig is always empty. Reading that is what made this
	// diagnostic report current='' at every GN-00-1.
	if (USheikMatchmakingCallbacks* mmc = LiveMatchmakingCallbacks())
	{
		if (UFunction* fn = UObject::FindObject<UFunction>(
				"Function Sheik.SheikMatchmakingCallbacks.GetCurrentMatchConfig"))
		{
			USheikMatchmakingCallbacks_GetCurrentMatchConfig_Params p{};
			if (GuardedProcessEvent(mmc, fn, &p))
			{
				std::string cfg;
				const FString& n = p.ReturnValue;
				if (n.Data())
					for (int32_t c = 0; c + 1 < n.Count() && c < 64; ++c)
						cfg += (n.Data()[c] >= 32 && n.Data()[c] < 127)
							? static_cast<char>(n.Data()[c]) : '?';
				Say("MODECFG " + std::string(why) + ": current='" + cfg + "'");
			}
		}
		if (UFunction* fn = UObject::FindObject<UFunction>(
				"Function Sheik.SheikMatchmakingCallbacks.IsInMatchmaking"))
		{
			USheikMatchmakingCallbacks_IsInMatchmaking_Params p{};
			if (GuardedProcessEvent(mmc, fn, &p))
				Say("MODECFG " + std::string(why) + ": InMatchmaking=" +
					std::to_string(p.ReturnValue ? 1 : 0));
		}
		if (UFunction* fn = UObject::FindObject<UFunction>(
				"Function Sheik.SheikMatchmakingCallbacks.GetMatchmakingStatus"))
		{
			USheikMatchmakingCallbacks_GetMatchmakingStatus_Params p{};
			if (GuardedProcessEvent(mmc, fn, &p))
				Say("MODECFG " + std::string(why) + ": MMStatus=" +
					std::to_string(static_cast<int>(p.ReturnValue)));
		}
	}

	// Phantom-member census: count live objects per lobby actor/widget class.
	// A hidden second party-presentation actor would read as a "group" to the
	// play validation even though the party roster shows one member.
	// Gated off by default - the object walk + per-class samples spam the log.
	if (NativeDiagnosticsEnabled())
	{
		static const char* keys[] = {
			"MenuActor", "PP_SheikCharacter", "PartySlot", "TeammateInfo",
			"PlayButton", "PopupSystem", "ErrorPopup", "GameModesScreen",
			"ScreenLandingPage", "PartySystem" };
		std::unordered_map<std::string, int> counts;
		std::unordered_map<std::string, std::string> sample;
		for (UObject* o : UObject::FindObjects<UObject>())
		{
			if (!o || !o->Class) continue;
			const std::string cn = o->Class->GetName();
			for (const char* k : keys)
				if (cn.find(k) != std::string::npos)
				{
					++counts[k];
					if (sample[k].size() < 400)
						sample[k] += sample[k].empty() ? o->GetName() : "," + o->GetName();
				}
		}
		std::string line = "CENSUS " + std::string(why) + ":";
		for (const char* k : keys)
			if (counts[k])
				line += " " + std::string(k) + "=" + std::to_string(counts[k]) +
				        "[" + sample[k] + "]";
		Say(line);
	}

	// Mode-screen populate inputs: the GameModesScreen ubergraph gates its card
	// build on SheikUITitleStorageInterface::IsDataRetrievalComplete, and
	// UpdateChangeModeButton / IsValidMatchConfig / SetGameModeLabel all read the
	// FILTERED GetListOfMatchmakingConfigs (only match_config_type=="excluded" or
	// mode=="playground" survive FUN_1414d4d50). Raw MatchmakingConfigs=5 proved
	// nothing, so log what the natives actually hand the UI. Bounded probe: the
	// by-value TArray ReturnValue leaks its inner allocations, so cap the calls.
	{
		static int s_PopProbe = 0;
		if (s_PopProbe < 40)
		{
			int retrieval = -1, moduleRows = -1, listCount = -1;
			std::string names;
			if (USheikGameInstance* gi = FindLiveObject<USheikGameInstance>())
			{
				if (USheikUITitleStorageInterface* ui = gi->UITitleStorageInterface)
				{
					moduleRows = ui->GameModeModuleDataList.Count();
					if (UFunction* fn = UObject::FindObject<UFunction>(
							"Function Sheik.SheikUITitleStorageInterface.IsDataRetrievalComplete"))
					{
						USheikUITitleStorageInterface_IsDataRetrievalComplete_Params p{};
						if (GuardedProcessEvent(ui, fn, &p))
							retrieval = p.ReturnValue ? 1 : 0;
						// Retrieval actually completed (all six lists parsed)
						// but the engine's completion flag at +0x159 never set
						// under the backend, so IsDataRetrievalComplete stays
						// false forever: the mode screen sits on its
						// CircularLoadingWIdget, UpdateChangeModeButton hides
						// the R control, and anything bound to OnDataRetrieved
						// sleeps. Set the flag and rebroadcast the delegate.
						if (retrieval == 0 && moduleRows > 0 &&
							ui->NoticesDataList.Count() > 0 &&
							ui->RMTEntitlementImageDataList.Count() > 0)
						{
							RVLog::Line("LOBBY", "UI lists present; awaiting native retrieval completion");
						}
					}
					// Which of the 6 manifest files parsed, and what's in the
					// missed-offset region where the completion flag/pending
					// counters must live. A list stuck at 0 names the file
					// whose parse failed; a nonzero int in the gap is likely
					// the outstanding-request count keeping the flag false.
					Say("MODEPROBE-TS lists: notices=" +
						std::to_string(ui->NoticesDataList.Count()) +
						" notices2=" + std::to_string(ui->GlobalNoticeControlsList.Count()) +
						" rmtimg=" + std::to_string(ui->RMTEntitlementImageDataList.Count()) +
						" featent=" + std::to_string(ui->FeatureEntitlementDataList.Count()) +
						" gamemode=" + std::to_string(moduleRows) +
						" rmtcat=" + std::to_string(ui->RMTCategoryDefinitionList.Count()) +
						" maxparty=" + std::to_string(ui->MaxPartySize));
					// Feature entitlements gate the Restricted Matches buttons (and
					// the crossplay rows). One row ships with the title: name it.
					for (int i = 0; i < ui->FeatureEntitlementDataList.Count() && i < 8; ++i)
					{
						const auto& row = ui->FeatureEntitlementDataList[i];
						Say("FEATENT '" + NarrowFStr(row.FeatureName) + "' enabled=" +
						    (row.bIsEnabled ? "1" : "0"));
					}
					std::string hex;
					const unsigned char* gap =
						reinterpret_cast<const unsigned char*>(ui) + 0x38;
					for (int b = 0; b < 0xB0; ++b)
					{
						char hb[4];
						snprintf(hb, sizeof(hb), "%02x", gap[b]);
						hex += hb;
						if (b % 16 == 15) hex += ' ';
					}
					Say("MODEPROBE-TS gap[0x38-0xE8]: " + hex);
				}
				if (USheikMatchmakingCallbacks* mm = FindLiveObject<USheikMatchmakingCallbacks>())
					if (UFunction* fn = UObject::FindObject<UFunction>(
							"Function Sheik.SheikMatchmakingCallbacks.GetListOfMatchmakingConfigs"))
					{
						USheikMatchmakingCallbacks_GetListOfMatchmakingConfigs_Params p{};
						if (GuardedProcessEvent(mm, fn, &p))
						{
							listCount = p.ReturnValue.Count();
							for (int32_t i = 0; i < p.ReturnValue.Count() && i < 8; ++i)
							{
								const FString& n = p.ReturnValue[i].ConfigurationName;
								if (!names.empty()) names += ",";
								if (n.Data())
									for (int32_t c = 0; c + 1 < n.Count() && c < 48; ++c)
										names += (n.Data()[c] >= 32 && n.Data()[c] < 127)
											? static_cast<char>(n.Data()[c]) : '?';
								// The Create Restricted Match screen only offers configs the
								// backend marked restricted, so show the flag that decides it.
								names += p.ReturnValue[i].bRestricted ? "(R)" : "(-)";
							}
						}
					}
			}
			++s_PopProbe;
			Say("MODEPROBE " + std::string(why) +
				": RetrievalComplete=" + std::to_string(retrieval) +
				" ModuleRows=" + std::to_string(moduleRows) +
				" FilteredConfigs=" + std::to_string(listCount) +
				" List=[" + names + "]");
		}
	}
}

// True when the local player's replicated TeamID resolves to a TeamsInMatch
// entry holding two or more members - the authoritative "real squad" check.
// AllTeammatesID is not consulted: the matchmaker admission path fills it but
// the closed-group registration (FUN_141333EE0) does not.
// Quit-match return state: the tick latches s_SawMatchWorld while a GameState
// exists (match/playground worlds only - the frontend map has none); the
// ProcessEvent hook schedules s_LobbyActorsAt when the frontend map comes
// back after one, so the lobby actor re-drive respawns remote party members'
// beach-chair characters.
static bool s_SawMatchWorld = false;
static ULONGLONG s_LobbyActorsAt = 0;

// Pointer walk over GameState/PlayerState/team array - all of these go stale
// during match->frontend teardown (observed AV reading 0xFFFFFFFFFFFFFFFF after
// Quit Match). Must stay POD-only so __try is legal here.
static bool LocalPlayerHasReplicatedTeammatesLeaf()
{
	__try
	{
		UWorld* world = UWorld::GWorld[0];
		if (!world || !world->GameState) return false;
		if (UGameplayStatics* gs = UObject::FindObject<UGameplayStatics>())
			if (APlayerController* pc = gs->GetPlayerController(world, 0))
				if (APlayerState* lps = pc->PlayerState)
				{
					auto* base = reinterpret_cast<const uint8_t*>(lps);
					if (*reinterpret_cast<const int32_t*>(base + 0x0A28 + 0x8) > 0)
						return true;
					FGuid myTeam{};
					memcpy(&myTeam, base + 0x038C, sizeof(myTeam));
					if ((myTeam.A | myTeam.B | myTeam.C | myTeam.D) == 0)
						return false;
					char* teamsBase = reinterpret_cast<char*>(world->GameState) + 0x3C0;
					char* tdata = *reinterpret_cast<char**>(teamsBase);
					const int32_t tcount = *reinterpret_cast<int32_t*>(teamsBase + 8);
					for (int32_t t = 0; tdata && t < tcount && t < 64; ++t)
					{
						char* team = tdata + (size_t)t * 0x48;
						if (memcmp(team + 0x20, &myTeam, sizeof(myTeam)) == 0)
							return *reinterpret_cast<int32_t*>(team + 0x10 + 8) >= 2;
					}
				}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
	return false;
}

static bool LocalPlayerHasReplicatedTeammates()
{
	// Called from the ProcessEvent hook - cache briefly so the object-table
	// scan doesn't run on every teammate-widget event.
	static ULONGLONG s_CacheTick = 0;
	static bool s_Cached = false;
	const ULONGLONG now = GetTickCount64();
	if (now - s_CacheTick < 500)
		return s_Cached;
	s_CacheTick = now;
	s_Cached = LocalPlayerHasReplicatedTeammatesLeaf();
	return s_Cached;
}

// The Playground badge is a party-roster bar, not a teammate HUD - it lists
// cozmo party members (names + mic) regardless of team state, and in
// Playground it renders instead of the Duos-style health rows. Per user:
// hide it unconditionally - the class only ever exists in Playground, so
// Duos/Trios/Quads (WBP_Sheik_TeammateInfo_C) are untouched.
static bool ShouldCollapseSoloPartyBadge(const std::string& cls)
{
	return cls == "WBP_Sheik_TeammateInfo_Playground_C";
}

static bool InterestingHudClass(const std::string& cls)
{
	return cls.find("Teammate") != std::string::npos ||
	       cls.find("PartySystem") != std::string::npos ||
	       cls.find("PartySlot") != std::string::npos ||
	       cls.find("HUD") != std::string::npos ||
	       cls.find("GameMode") != std::string::npos ||
	       cls.find("ModeSelect") != std::string::npos ||
	       cls.find("Spinner") != std::string::npos ||
	       cls.find("Throbber") != std::string::npos ||
	       cls.find("Matchmaking") != std::string::npos;
}

// ---------------------------------------------------------------------------
// Launch-time native LeaveParty (one-shot).
//
// The backend keeps party membership alive across a reconnect grace window
// (cozmo-server.js `departures`) and rehydrate() re-pushes it the moment the
// /party socket opens â€” so a fresh launch can resurrect a stale party and the
// native manager sees HasCozmoParty before the game ever asks to create one.
// Retail flow also auto-creates a 1-member Cozmo "team party" at login
// (CreateTeamPartyIfNotRunning -> Task_CreateParty [1,0,0,0,0]).
//
// For a bounded window after the party manager first exists, the first party
// observed with <=1 member is left natively (LeaveParty emits leave_party on
// the socket AND clears native state â€” cleaner than rejecting create). A
// party that already contains a remote member is a real party and is kept.
// ---------------------------------------------------------------------------
static void LeaveStaleSoloPartyAtLaunch()
{
	return; // native take-over test: no DLL-driven leave/recreate churn
	static bool s_Done = false;
	static ULONGLONG s_Deadline = 0;
	if (s_Done || !g_OrigProcessEvent) return;
	USheikPartyManager* pm = FindLiveObject<USheikPartyManager>();
	if (!pm) return;
	const ULONGLONG now = GetTickCount64();
	if (s_Deadline == 0) s_Deadline = now + 90000; // covers connect + auto-create
	if (now > s_Deadline)
	{
		s_Done = true;
		Say("launch-leave: window expired, no party observed");
		return;
	}
	UFunction* fnHas = UObject::FindObject<UFunction>(
		"Function Sheik.SheikPartyManager.HasCozmoParty");
	if (!fnHas || CallPartyBool(pm, fnHas) != 1) return; // no party yet

	int memberCount = -1;
	if (UFunction* fnNames = UObject::FindObject<UFunction>(
		"Function Sheik.SheikPartyManager.GetPartyMemberNames"))
		memberCount = CallPartyMemberCount(pm, fnNames);
	s_Done = true;
	if (memberCount > 1)
	{
		Say("launch-leave: party has remote members (" + std::to_string(memberCount) +
			") - keeping real party");
		return;
	}
	UFunction* fnLeave = UObject::FindObject<UFunction>(
		"Function Sheik.SheikPartyManager.LeaveParty");
	if (!fnLeave) { Say("launch-leave: LeaveParty UFunction not found"); return; }
	struct { bool bLeaveCozmoParty; bool bLeaveTeamParty; } p{ true, true };
	const bool ok = GuardedProcessEvent(pm, fnLeave, &p);
	Say(std::string("launch-leave: LeaveParty(cozmo,team) for stale/solo party -> ") +
		(ok ? "issued" : "FAULT"));
	DumpPartyState("post-launch-leave");
}

// ---------------------------------------------------------------------------
// ProcessEvent hook -> swallow DoLogoutError(PD-012) (ported from the full
// client's SaveTracer.cpp).
//
// The rep system's post-parse guarded upload runs on EVERY frontend entry
// (returning from a match included) and fails client-side with
// Upload_NoPlayerDataLoaded (System=2, CallCode=1, ErrorCode=2). Its error
// handler runs FSheikTask_Logout -> FrontendToEntry kick + "Unable to Read
// Game Data" (TS-11-1). Swallowing that exact error keeps the frontend;
// later uploads still succeed once the doc is loaded.
// ---------------------------------------------------------------------------
// POD-only SEH readers - __try cannot coexist with C++ object unwinding, so
// these helpers must stay free of std::string / other non-POD locals.
static bool TryReadFText(const void* ftextAddr, wchar_t* out, int outLen)
{
	out[0] = 0;
	if (!ftextAddr || !out || outLen <= 0) return false;
	__try
	{
		void* data = *reinterpret_cast<void* const*>(ftextAddr);
		if (!data) return true;
		const wchar_t* s = *reinterpret_cast<const wchar_t* const*>(
			reinterpret_cast<const char*>(data) + 0x28);
		if (!s) return true;
		wcsncpy_s(out, static_cast<size_t>(outLen), s, _TRUNCATE);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; return false; }
}

static std::string NarrowBuf(const wchar_t* s)
{
	std::string r;
	if (!s) return r;
	for (int i = 0; i < 512 && s[i]; ++i)
		r += (s[i] >= 32 && s[i] < 127) ? (char)s[i] : '?';
	return r;
}

static std::string NarrowFStr(const FString& s)
{
	std::string r;
	const wchar_t* d = s.Data();
	if (!d) return r;
	const int32_t n = s.Count();
	for (int32_t i = 0; i + 1 < n && i < 128; ++i)
		r += (d[i] >= 32 && d[i] < 127) ? (char)d[i] : '?';
	return r;
}

// One-shot dump of the native inputs that decide CurrentMatchConfig, plus the
// Func RVAs of the natives involved so they can be decompiled offline.
static void DumpModeSelectionState(USheikMatchmakingCallbacks* mm,
	USheikGameInstance* gi, const FString& resolved)
{
	const uintptr_t base =
		reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
	Say("MODESEL resolved='" + NarrowFStr(resolved) + "'");
	if (gi)
	{
		Say("MODESEL gi.CozmoMatchmakingConfig='" +
			NarrowFStr(gi->CozmoMatchmakingConfig) + "'");
		if (gi->SheikSavedSettings)
			Say("MODESEL saved.LastPlayedMatchmakingConfig='" +
				NarrowFStr(gi->SheikSavedSettings->LastPlayedMatchmakingConfig) +
				"'");
		else
			Say("MODESEL saved settings null");
	}
	static const char* kFuncs[] = {
		"Function Sheik.SheikMatchmakingCallbacks.GetUpdatedCurrentMatchConfig",
		"Function Sheik.SheikMatchmakingCallbacks.StartMatchmaking",
		"Function Sheik.SheikMatchmakingCallbacks.GetMatchConfiguration",
		"Function Sheik.SheikMatchmakingCallbacks.RefreshMatchmakingConfigsList",
		"Function Sheik.SheikGameInstance.GetDesiredMatchConfigTypeForPlayer",
		"Function Sheik.SheikGameInstance.GetSheikSavedSettings",
		"Function Sheik.SheikPartyManager.CheckActivityForMatchmakingConfig",
		"Function Sheik.SheikPartyManager.IsAttemptingMatchmaking",
		"Function Sheik.SheikPartyManager.SetAttemptingMatchmaking",
		"Function Sheik.SheikPartyManager.IsLocalPlayerPartyLeader",
	};
	for (const char* name : kFuncs)
	{
		if (UFunction* f = UObject::FindObject<UFunction>(name))
		{
			char buf[160];
			sprintf_s(buf, "FUNCRVA %s Func=%p RVA=0x%llX", name,
				reinterpret_cast<void*>(f->Func),
				reinterpret_cast<uintptr_t>(f->Func) - base);
			Say(buf);
		}
		else
			Say(std::string("FUNCRVA ") + name + " unresolved");
	}
	(void)mm;
}

// POD-only SEH check: is p a live UObject whose Class == the UFunction class?
// UObject::ClassPrivate sits at +0x10.
static bool TryIsUFunction(const void* p, const void* ufuncClass)
{
	__try
	{
		if (!p || !ufuncClass) return false;
		const void* cls = *reinterpret_cast<void* const*>(
			reinterpret_cast<const char*>(p) + 0x10);
		return cls == ufuncClass;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// POD-only SEH stack scan: Blueprint self-calls (EX_LocalFinalFunction) never
// pass through ProcessEvent, so the widget graph that raises a popup is
// invisible to the PE hook. ProcessInternal keeps the live FFrame on the native
// stack, and FFrame holds Node (UFunction*) followed by Object (instance). Find
// those pairs: node->Outer (the owning UClass) must equal obj->Class.
// Returns the count; the caller formats names outside SEH.
static int ScanBpStackLeaf(void* ufuncClass, void** nodes, void** objs, int maxNodes)
{
	int n = 0;
	__try
	{
		void** base = &ufuncClass;
		for (int i = 0; i < 0x800 && n < maxNodes; ++i)
		{
			void* node = base[i];
			if (!node) continue;
			void* cls = *reinterpret_cast<void**>(reinterpret_cast<char*>(node) + 0x10);
			if (cls != ufuncClass) continue;
			void* owner = *reinterpret_cast<void**>(reinterpret_cast<char*>(node) + 0x20);
			if (!owner) continue;
			void* obj = base[i + 1];
			if (!obj) continue;
			void* objCls = *reinterpret_cast<void**>(reinterpret_cast<char*>(obj) + 0x10);
			if (objCls != owner) continue;
			nodes[n] = node;
			objs[n] = obj;
			++n;
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { n = 0; }
	return n;
}

// POD-only FName decode for bytecode scanning. Reads the global FName pool;
// returns false for invalid indices, wide names, and non-printable content.
static bool TryReadFName(int32_t idx, char* out, int outLen)
{
	out[0] = 0;
	__try
	{
		FNamePool& pool = FName::GetGlobalNames();
		if (!pool.IsValidIndex(idx)) return false;
		FNameEntry* e = pool.GetById(idx);
		if (!e || e->Header.bIsWide) return false;
		const int len = e->Header.Len;
		if (len <= 0 || len > 200) return false;
		const int n = len < outLen - 1 ? len : outLen - 1;
		for (int i = 0; i < n; ++i)
		{
			const char c = e->AnsiName[i];
			if (c < 32 || c >= 127) return false;
			out[i] = c;
		}
		out[n] = 0;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; return false; }
}

// Dumps a UFunction's bytecode and resolves every embedded UFunction* -
// reveals the EX_CallMath natives a BP graph invokes directly, which never
// pass through ProcessEvent and so never appear in the PE/TRACE logging.
static void DumpFunctionScript(UFunction* fn)
{
	static std::unordered_set<const void*> s_Dumped;
	if (!fn || !s_Dumped.insert(fn).second) return;
	auto* st = reinterpret_cast<UStruct*>(fn);
	const uint8_t* data = st->Script._data;
	const int len = st->Script._count;
	Say("SCRIPT " + fn->GetName() + " len=" + std::to_string(len));
	if (!data || len <= 0) return;
	static const void* s_FnClass = nullptr;
	if (!s_FnClass)
		s_FnClass = UObject::FindObject<UClass>("Class CoreUObject.Function");
	// raw hex dump (capped) so unrecognized operand encodings stay visible
	std::string hex;
	for (int i = 0; i < len && i < 0x1000; ++i)   // was 0x200 - too short to reach the
	                                             // interesting branches in bigger graphs
	{
		char hb[4];
		snprintf(hb, sizeof(hb), "%02x", data[i]);
		hex += hb;
		if ((i & 7) == 7) hex += ' ';
	}
	Say("SCRIPTHEX " + fn->GetName() + ": " + hex);
	for (int off = 0; off + 8 <= len; ++off)
	{
		const void* v = *reinterpret_cast<void* const*>(data + off);
		const uintptr_t u = reinterpret_cast<uintptr_t>(v);
		if ((u & 7) != 0 || u < 0x10000 || u >= 0x800000000000) continue;
		if (!TryIsUFunction(v, s_FnClass)) continue;
		char buf[16];
		snprintf(buf, sizeof(buf), "+0x%x", off);
		Say("SCRIPTREF " + fn->GetName() + " " + buf + " " +
		    static_cast<const UObject*>(v)->GetFullName());
	}
	// EX_LocalFunction operands embed FName indexes (not pointers). Decode every
	// 4-aligned int32, but only log names that are real functions on the owning
	// class - filters the coincidental pool hits (asset paths, 'None', etc.).
	// Build the name filter from the owning class of THIS fn (was hardcoded to
	// the play-button class - other widgets' LOCALFN names never matched).
	static std::unordered_map<std::string, std::unordered_set<std::string>> s_ClassFnsMap;
	const std::string ownerPrefix = fn->Outer
		? std::string(fn->Outer->GetName()) + "." : std::string();
	auto& classFns = s_ClassFnsMap[ownerPrefix];
	if (classFns.empty())
		for (UFunction* f : UObject::FindObjects<UFunction>())
			if (f && f->GetFullName().find(ownerPrefix) != std::string::npos)
				classFns.insert(f->GetName());
	// Step by 1, not 4: a local call is the opcode byte (EX_LocalFinalFunction 0x46 /
	// EX_LocalVirtualFunction 0x45) followed by the FName, so the name sits at an offset
	// that is NOT 4-aligned. Scanning on 4 silently skipped every one of them - which is
	// why the caller of OpenRestrictedMatchErrorPopup never showed up in any dump. The
	// "is it a real function on this class" filter below keeps the extra noise out.
	for (int off = 0; off + 4 <= len; off += 1)
	{
		const int32_t idx = *reinterpret_cast<const int32_t*>(data + off);
		char nb[256];
		if (TryReadFName(idx, nb, sizeof(nb)) && classFns.count(nb))
		{
			char ob[16];
			snprintf(ob, sizeof(ob), "+0x%x", off);
			Say("LOCALFN " + fn->GetName() + " " + ob + " '" + nb + "'");
		}
	}
}

// Binary companion to the SCRIPT/SCRIPTHEX lines: the live Script bytes plus a
// resolved-refs map, written under %TEMP%\RVTester. The cooked .uasset cannot be
// parsed by field offset on this build (shifted UStruct layout), so this is the
// only faithful view of a Blueprint graph. Dev-only, invoked by the marker file.
static void DumpScriptBinary(UFunction* fn)
{
	if (!fn) return;
	auto* st = reinterpret_cast<UStruct*>(fn);
	const uint8_t* data = st->Script._data;
	const int len = st->Script._count;
	if (!data || len <= 0) return;

	wchar_t tmp[MAX_PATH] = {};
	GetTempPathW(MAX_PATH, tmp);
	std::wstring dir = std::wstring(tmp) + L"RVTester";
	CreateDirectoryW(dir.c_str(), nullptr);

	std::string safe = fn->GetName();
	for (char& c : safe)
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '_'))
			c = '_';
	// Name+len+address: several UFunction objects can share a name (CDO vs live
	// class after a frontend reload) with different bytecode. Keep them apart.
	wchar_t uniq[64];
	swprintf(uniq, 64, L"_%d_%p", len, static_cast<void*>(fn));
	const std::wstring base = dir + L"\\script_" + std::wstring(safe.begin(), safe.end()) +
		std::wstring(uniq, uniq + wcslen(uniq));

	HANDLE h = CreateFileW((base + L".bin").c_str(), GENERIC_WRITE, 0, nullptr,
	                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h != INVALID_HANDLE_VALUE)
	{
		DWORD wrote = 0;
		WriteFile(h, &len, sizeof(len), &wrote, nullptr);
		WriteFile(h, data, static_cast<DWORD>(len), &wrote, nullptr);
		CloseHandle(h);
	}

	std::string refs;
	refs += "SCRIPT " + fn->GetName() + " len=" + std::to_string(len) + "\r\n";
	void* fnClass = UObject::FindObject<UClass>("Class CoreUObject.Function");
	for (int off = 0; off + 8 <= len; ++off)
	{
		const void* v = *reinterpret_cast<void* const*>(data + off);
		if (!TryIsUFunction(v, fnClass)) continue;
		char ob[32];
		snprintf(ob, sizeof(ob), "0x%x ", off);
		refs += ob;
		refs += static_cast<const UObject*>(v)->GetFullName();
		refs += "\r\n";
	}
	h = CreateFileW((base + L".refs.txt").c_str(), GENERIC_WRITE, 0, nullptr,
	                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h != INVALID_HANDLE_VALUE)
	{
		DWORD wrote = 0;
		WriteFile(h, refs.data(), static_cast<DWORD>(refs.size()), &wrote, nullptr);
		CloseHandle(h);
	}
}

// POD-only forward shim: __try is illegal in a function holding C++ objects
// with destructors, and PatchProcessEvent builds std::strings above. Frontend
// reload tears party widgets down (OnPartyLeft / party-slot bound events) while
// the engine dispatches deeper inside g_OrigProcessEvent; a fault there must
// not take the whole game down. Catch exactly the forward (returns 1 = faulted);
// the caller logs which Class::Function was being delivered.
static int __fastcall ForwardEngineProcessEvent(UObject* obj, UFunction* fn, void* parms)
{
	__try
	{
		if (g_OrigProcessEvent)
			g_OrigProcessEvent(obj, fn, parms);
		return 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return 1;
	}
}

// ---------------------------------------------------------------------------
// Stuck popup-input watchdog. A modal popup puts the HUD's input-handling
// system into "consume all input" (engine log: UIGUI_InputHandlingSystem::
// ConsumeAllInputEvents - All Input Events are now being consumed by ...). If
// that popup never dismisses (frontend reload, swallowed error popup, dead
// backend beneath an error queue) the consume layer stays up forever and the
// whole lobby stops taking clicks/keys â€” the "tiles + Play do nothing" we see
// on every fresh lobby. Watch for consume calls never followed by a stop call
// within 2s, then call StopConsumptionOfAllInputEvents on the live input
// system (idempotent; engine logs "no longer being consumed by a widget").
// ---------------------------------------------------------------------------
static ULONGLONG s_InputConsumeTick = 0;   // last ConsumeAllInputEvents PE
static ULONGLONG s_InputStopTick = 0;      // last StopConsumptionOfAllInputEvents PE
static ULONGLONG s_LastInputFixLog = 0;
static std::string s_InputConsumer;        // "Class::Name" that grabbed input

static void KillStuckPopupInputConsumption(const ULONGLONG now)
{
	if (!s_InputConsumeTick || s_InputConsumeTick <= s_InputStopTick)
		return;
	if (now - s_InputConsumeTick < 2000)
		return; // give a legit popup its 2s to dismiss itself
	// The input grab is realized through UIGUI_WidgetBase (ConsumeAllInputEvents
	// / StopConsumptionOfAllInputEvents); the system logs which widget consumed.
	// Prefer the exact consumer recorded by PE (reload-safe: matched by name),
	// then fall back to the modal-popup host and the generic loading
	// "ConsumeInput" widget â€” the only consumers that can leave the lobby stuck.
	static UFunction* s_StopFn = nullptr;
	if (!s_StopFn)
		s_StopFn = UObject::FindObject<UFunction>(
			"Function IGUserInterface.IGUI_WidgetBase.StopConsumptionOfAllInputEvents");
	if (!s_StopFn)
		return;
	bool did = false;
	std::string hit;
	for (UObject* o : UObject::FindObjects<UObject>())
	{
		if (!o || !o->Class || o->GetName().empty())
			continue;
		const std::string nm = o->GetName();
		if (nm.compare(0, 9, "Default__") == 0)
			continue;
		const std::string cn = o->Class->GetName();
		const bool isConsumer = !s_InputConsumer.empty() &&
			(cn + "::" + nm) == s_InputConsumer;
		if (!isConsumer &&
		    cn.find("PopupSystem") == std::string::npos &&
		    cn.find("ConsumeInput") == std::string::npos &&
		    nm.find("ConsumeInput") == std::string::npos)
			continue;
		GuardedProcessEvent(o, s_StopFn, nullptr);
		if (!did) { did = true; hit = cn + "::" + nm; }
	}
	if (did)
	{
		s_InputStopTick = GetTickCount64(); // mirror what the PE will do
		s_InputConsumer.clear();
		if (now - s_LastInputFixLog >= 10000)
		{
			s_LastInputFixLog = now;
			Say("INPUT-FIX: cleared stale popup input consumption on " + hit);
		}
	}
}

// SEH leaf: turn the local player's own crossplay SETTING on
// (USheikSavedSettings::bEnableCrossplay, +0x112; the owning pointer is
// USheikGameInstance+0x0C60). Every player here is PC through our own backend, so the
// platform difference the setting guards against cannot arise - but Restricted Matches
// read it through WBP_Sheik_Social_Settings_C::IsCrossplayEnabled and refuse with
// "Crossplay not enabled" / GN-00-1 while it is false. The in-game row cannot change it
// (no platform privileges), so it is forced here. Returns true when it flipped.
// Pairs with the params+0x20 pin in RewritePlayerNameLeaf: setting and published
// attribute must agree, or the join validation raises GN-00-1 instead.
// Returns a status so the caller can always say what happened: 0 flipped, 1 already on,
// 2 settings pointer null, 3 faulted. outPrev gets the byte as found.
static int ForceCrossplaySettingLeaf(void* gameInstance, unsigned* outPrev)
{
	__try
	{
		auto* settings = *reinterpret_cast<uint8_t**>(
			static_cast<uint8_t*>(gameInstance) + 0x0C60);
		if (!settings) return 2;
		uint8_t* flag = settings + 0x112;
		*outPrev = *flag;
		if (*flag == 1) return 1;
		*flag = 1;
		return 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return 3; }
}

// SEH leaf: rewrite the PlayerName FString param (offset 0) of
// USheikPartyManager::UpdatePlayerAttributeData to our guest name. Returns
// true when a rewrite happened. Kept out of PatchProcessEvent because __try
// cannot coexist with its object-unwinding locals.
static bool RewritePlayerNameLeaf(void* parms)
{
	__try
	{
		// CrossPlaySettingEnabled lives at params+0x20. The join validation compares the
		// joiner's setting against the target's stored attribute, so a mismatch raises
		// GN-00-1 - every client must publish the SAME value. This used to pin 0, because
		// the game's own UpdateCrossPlayEnabledSetting resolved FALSE while our publish
		// used TRUE. Restricted Matches read the SETTING itself
		// (USheikSavedSettings::bEnableCrossplay, via IsCrossplayEnabled) rather than this
		// attribute, and refuse with "Crossplay not enabled" while it is false - so the
		// agreement is now on TRUE at both ends: ForceCrossplaySettingLeaf turns the
		// setting on, and this pins the published attribute to match it.
		*reinterpret_cast<int32_t*>(static_cast<char*>(parms) + 0x20) = 1;
		struct FStringLayout { wchar_t* Data; int32_t Count; int32_t Max; };
		auto* nm = reinterpret_cast<FStringLayout*>(parms);
		const std::wstring& gn = ResolvedGuestName();
		if (nm->Data && wcscmp(nm->Data, gn.c_str()) == 0)
			return false;
		return SetEngineFString(nm, gn.c_str(),
			static_cast<int32_t>(gn.size()) + 1);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// UWBP_Sheik_ScreenEOM_C::CurrentMatchConfig (FString @0x638) - that widget class
// isn't in the compiled SDK. SEH leaf: no C++ objects, so __try is allowed here.
static bool ReadEomMatchConfig(const UObject* eom, wchar_t* out, int cap)
{
	__try
	{
		const FString* s = reinterpret_cast<const FString*>(
			reinterpret_cast<const uint8_t*>(eom) + 0x638);
		const int n = s->Count();
		if (!s->Data() || n <= 1 || n > cap) return false;
		memcpy(out, s->Data(), sizeof(wchar_t) * n);
		out[n - 1] = 0;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---------------------------------------------------------------------------
// Play Again. The native end-of-match "Play Again" handler never reaches
// SheikMatchmakingCallbacks::StartMatchmaking on this backend (its hotfix/party
// gate bails silently), and once a BR round ENDS the game drops into post-match
// free roam, where the same screen offers "Respawn" instead - so a winner (or the
// last player out) had no way to queue. Both now start the search through the
// same native call the lobby Play button ends in, for the config this match was
// played on: the backend ticket, queued UI and later travel all run the game's
// own way. The backend holds a BR ticket until the mode's next fresh match.
// ---------------------------------------------------------------------------
// Pointer member of a widget/UObject by offset (EOM and LegendKey widget classes
// are not in the compiled SDK). SEH leaf.
static UObject* ReadObjPtr(const void* base, size_t off)
{
	__try { return base ? *reinterpret_cast<UObject* const*>(reinterpret_cast<const uint8_t*>(base) + off) : nullptr; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// Test launcher support (test dll\LAUNCH_CLIENT.ps1 passes -RVTestKeeper): when this
// client's player wins, drop %TEMP%\RVTester\winner-<pid>.txt so the window keeper can put
// the winner full screen for screenshots; removed when the next map loads. Nothing
// happens without the flag.
static bool TestKeeperEnabled()
{
	static const int v = TestArg(L"-RVTestKeeper") ? 1 : 0;
	return v != 0;
}
static std::wstring WinnerMarkerPath()
{
	wchar_t tmp[MAX_PATH] = {};
	GetTempPathW(MAX_PATH, tmp);
	std::wstring dir = std::wstring(tmp) + L"RVTester";
	CreateDirectoryW(dir.c_str(), nullptr);
	return dir + L"\\winner-" + std::to_wstring(GetCurrentProcessId()) + L".txt";
}
static bool ReadBoolAt(const void* base, size_t off)
{
	__try { return base && *(reinterpret_cast<const uint8_t*>(base) + off) != 0; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool s_EomShownThisMatch = false;   // EOM screen opened in the current match world
static std::wstring s_EomConfig;           // that match's config, captured at ShowScreen
static bool s_EomRoundOver = false;        // flow went back to FreeRoam after the EOM (round finished)
// A Play Again search started from the EOM is live. With one server per mode the old
// server restarts under the player before the ticket can place them; the game's
// connection-lost handler (SheikGameInstance_BP_C::HandleNetworkError) then cancels
// the search natively (backend: stop-matchmaking "Cancelled by leader"). While this
// is set that handler is skipped - the engine still returns the client to the lobby,
// the native search keeps running and travels into the fresh match when it's placed.
static bool s_PlayAgainSearching = false;
// The config of the match we actually joined, captured when the game joins a found match
// (JoinFoundMatchmakingServer). Reading CurrentMatchConfig later (at death / end screen)
// was wrong: by then the lobby has reset it to its default BR selection, so a Playground
// player read as BR and got Play Again instead of Respawn. Kept until the next join.
static std::wstring s_JoinedConfig;
// Diagnostic only: this world's replicated flow was seen in a BR phase (1-4).
static bool s_WorldSawMatchFlow = false;

// The world we are in right now is Playground (map Playground_P). Decided from the loaded
// map itself, not from matchmaking configs: a Playground joined directly (launcher Join,
// invite, Discord) never passes JoinFoundMatchmakingServer, so s_JoinedConfig is empty or
// left over from an earlier BR match, and CurrentMatchConfig is the lobby's selection -
// Solo on every launch since 1.7.45. Either made Playground's Respawn queue for Solo.
static bool ReadGameModeLeaf(UWorld* world, UClass* gsClass, int* mode, int* team);   // defined below
static bool IsPlaygroundWorld()
{
	UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
	if (!w) return false;
	// The server's game mode, replicated on the game state (ESheikGameModeType: 1 = Battle
	// Royale, 2 = Playground). Playground runs on the SAME island map as BR (the server
	// starts it with ExecStartFromMD("playground")), so the map name can't tell them apart -
	// that check alone let Playground's Respawn/Play Again go to Solo matchmaking in 1.7.46.
	int mode = 0, team = 0;
	if (ReadGameModeLeaf(w, ASheikGameStateCommon::StaticClass(), &mode, &team) && mode != 0)
		return mode == 2;
	return w->GetName().find("Playground") != std::string::npos;   // game state not replicated yet
}

// BR only (battleroyale-solo/-duo/-trio/-quad). Anything else - Playground, or a
// config we could not read - is left completely native.
static bool IsBRConfig(const std::wstring& cfg)
{
	std::wstring l(cfg);
	for (auto& c : l) c = (wchar_t)towlower(c);
	return l.rfind(L"battleroyale", 0) == 0;
}

// BR match right now. cfg is the config read now; the one captured at join wins when we
// have it (see s_JoinedConfig).
static bool IsBRMatchNow(const std::wstring& cfg)
{
	if (IsPlaygroundWorld()) return false;   // the loaded map wins over any config
	return IsBRConfig(s_JoinedConfig.empty() ? cfg : s_JoinedConfig);
}

static std::wstring MatchConfigNow(UObject* eom)
{
	auto F2W = [](const FString& s) {
		return (s.Data() && s.Count() > 1) ? std::wstring(s.Data(), s.Data() + s.Count() - 1)
		                                   : std::wstring();
	};
	std::wstring cfg;
	if (USheikMatchmakingCallbacks* mm = FindLiveObject<USheikMatchmakingCallbacks>())
		cfg = F2W(mm->CurrentMatchConfig);
	if (cfg.empty() && eom)
	{
		wchar_t buf[128] = {};
		if (ReadEomMatchConfig(eom, buf, 128)) cfg = buf;
	}
	return cfg;
}

// Play Again requested in a match: the config to queue once the lobby is up.
// Calling SheikMatchmakingCallbacks::StartMatchmaking from INSIDE a match faults
// in native code (live test: guarded AV on every press) - it needs frontend-only
// state. A BR ticket can't place anyone before the mode's next match anyway, and
// the server hands every player to the lobby when the match ends, so the request
// is held here and started natively on lobby arrival (end of match OR Leave Match).
static UObject* FindLiveOwnerOf(UFunction* fn);

// Fault-capturing forward: like ForwardEngineProcessEvent, but reports where a
// native fault happened (module + offset) so an unhandled EOS/Cozmo path inside
// the game's own matchmaking can be found and bypassed. SEH leaf.
static int ForwardCaptureFault(UObject* obj, UFunction* fn, void* parms, void** faultAddr, DWORD* faultCode)
{
	__try
	{
		if (g_OrigProcessEvent) g_OrigProcessEvent(obj, fn, parms);
		return 0;
	}
	__except (*faultAddr = (GetExceptionInformation())->ExceptionRecord->ExceptionAddress,
	          *faultCode = (GetExceptionInformation())->ExceptionRecord->ExceptionCode,
	          EXCEPTION_EXECUTE_HANDLER)
	{
		return 1;
	}
}

static std::string DescribeCodeAddress(void* addr)
{
	HMODULE mod = nullptr;
	char path[MAX_PATH] = "?";
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCSTR>(addr), &mod) && mod)
		GetModuleFileNameA(mod, path, MAX_PATH);
	const char* base = strrchr(path, '\\');
	char buf[MAX_PATH + 48];
	sprintf_s(buf, "%s+0x%llX", base ? base + 1 : path,
		static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod)));
	return buf;
}

// With one server per mode, the finished match's server restarts while Play Again
// players still sit on its end-of-match screen. Stretch this client's connection timeout
// (default ~60 s) so the dead connection isn't noticed before the fresh match is up: the
// backend places the ticket and the game's own "match found" travel takes the player
// straight from the EOM screen into the new match - no lobby, no "connection lost".
// 10 min: a normal restart is ~2 min (end screen + boot), but a server that crashes on
// its first reboot (or a couple of times) needs another ~1.5 min per boot; the backend
// holds the ticket far longer (25 min). If the search ends without a match (cancelled /
// failed), the timeout goes back to normal so nobody sits on a dead end screen for 10 min.
static const float kPlayAgainConnTimeoutSec = 600.0f;
static const float kNormalConnTimeoutSec = 60.0f;
static void SetMatchConnectionTimeoutInner(float sec, bool raiseOnly)
{
	UWorld* w = UWorld::GWorld[0];
	if (!w || !w->NetDriver) return;
	float& t = w->NetDriver->ConnectionTimeout;
	if (raiseOnly ? t < sec : t > sec) t = sec;
}
static void StretchMatchConnectionTimeout()
{
	__try { SetMatchConnectionTimeoutInner(kPlayAgainConnTimeoutSec, true); }
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}
static void RestoreMatchConnectionTimeout()
{
	__try { SetMatchConnectionTimeoutInner(kNormalConnTimeoutSec, false); }
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Owner 2026-11-22 (private server hosts): the launcher follows a player into the next match on the
// private server they joined (PRIVFOLLOW). Play Again on THAT server must not queue for official
// matchmaking (it errored, or sent them to an official match): it keeps them on the end screen and the
// launcher joins the server's next lobby as soon as it opens.
static std::mutex s_PrivFollowMutex;
static std::string s_PrivFollow;   // lower-case host:port, "" = not following
void RVSetPrivateFollow(const std::string& address)
{
	std::string a;
	for (char c : address) if (!isspace((unsigned char)c)) a += (char)tolower((unsigned char)c);
	{
		std::lock_guard<std::mutex> lock(s_PrivFollowMutex);
		if (a == s_PrivFollow) return;
		s_PrivFollow = a;
	}
	RVLog::Line("PLAYAGAIN", a.empty() ? std::string("private server follow: off") : "private server follow: " + a);
}
static bool OnFollowedPrivateServer()
{
	std::string follow;
	{ std::lock_guard<std::mutex> lock(s_PrivFollowMutex); follow = s_PrivFollow; }
	if (follow.empty()) return false;
	std::string now = VoiceBridge::GameServer();   // normalized lower-case host:port
	return !now.empty() && now == follow;
}

// Owner 2026-11-23 (a private server host): knocked out early, waiting for the whole match to end is long.
// The first Play Again press still waits for this server's next match; a second press within 2 minutes is
// the other choice - stop following the server and queue for an official match now.
static ULONGLONG s_PrivStayAt = 0;
static void StartPlayAgain(const char* via, UObject* eom)
{
	if (OnFollowedPrivateServer())
	{
		const ULONGLONG t = GetTickCount64();
		if (s_PrivStayAt && t - s_PrivStayAt < 120000)
		{
			s_PrivStayAt = 0;
			RVSetPrivateFollow("");
			Bridge::Send("PRIVFOLLOW_STOP");   // the launcher stops following (and stops joining the next lobby)
			s_PlayAgainSearching = false;
			RestoreMatchConnectionTimeout();
			RVLog::Line("PLAYAGAIN", std::string(via) + " - private server: second press, stopped following - queueing for an official match");
			Notice::Show(L"Official match", L"Queueing for an official match instead of waiting for this server.");
			// fall through to the normal (official) Play Again below
		}
		else
		{
			if (s_PlayAgainSearching) return;
			s_PlayAgainSearching = true;   // one press is enough; the next world resets it
			s_PrivStayAt = t;
			StretchMatchConnectionTimeout();
			RVLog::Line("PLAYAGAIN", std::string(via) + " - private server: waiting for its next match (the launcher joins it), not queueing");
			Notice::Show(L"Next match", L"You'll join the next match on this server as soon as its lobby opens. "
				L"Don't want to wait? Press Play Again again to queue for an official match instead.");
			return;
		}
	}
	std::wstring cfg = MatchConfigNow(eom);
	if (cfg.empty()) cfg = s_EomConfig;
	if (!IsBRMatchNow(cfg))
	{
		RVLog::Line("PLAYAGAIN", std::string(via) + " - not a BR match ('" +
			std::string(cfg.begin(), cfg.end()) + "'), left native");
		return;
	}
	// bIsInMatchmaking stays 0 during a match (live test), so track our own search: a
	// second start while queued raises "Matchmaking Failed" popups.
	USheikMatchmakingCallbacks* mm = FindLiveObject<USheikMatchmakingCallbacks>();
	if (s_PlayAgainSearching || (mm && mm->bIsInMatchmaking)) { Say(std::string("PLAYAGAIN ") + via + " - already queued"); return; }

	// Party member (not the leader): only the leader can queue a party - the native
	// StartMatchmaking gate (Cozmo IsPartyLeader) refuses anyone else. The leader's
	// ticket carries the whole party and the backend sends every member into the
	// same match, where the server puts the party back on one team. So F here just
	// means "ready": keep this player on the end screen through the server restart
	// and let the leader's Play Again take them along.
	{
		int inParty = 0, isLeader = 0;
		wchar_t pid[128] = {}, lid[128] = {};
		if (ProbeCozmoDll(&inParty, &isLeader, pid, 128, lid, 128) == 1 && inParty && !isLeader &&
			CozmoPartyMemberCount() >= 2)
		{
			s_PlayAgainSearching = true;
			StretchMatchConnectionTimeout();
			RVLog::Line("PLAYAGAIN", std::string(via) + " - party member: ready, following the party leader's Play Again");
			return;
		}
	}

	// The EOM's own graph: OnMatchmakingPressed -> IsUserLoggedIntoCozmo ->
	// SheikHotfixSystem::StartDeferredHotfixCheck -> (hotfix callback) ->
	// HandleHotfixCallback(true) -> StartMatchmaking -> SheikMatchmakingCallbacks::
	// StartMatchmaking. the backend has no hotfix service, so the deferred check never
	// calls back and the chain stops there. Answer it the way the hotfix service would
	// ("up to date, go ahead"): run the EOM's own HandleHotfixCallback(true). From there
	// it is the game's native flow - queued banner, Cancel, ticket polling, travel.
	static UFunction* s_Handle = nullptr;
	if (!s_Handle)
		s_Handle = UObject::FindObject<UFunction>(
			"Function WBP_Sheik_ScreenEoM.WBP_Sheik_ScreenEOM_C.HandleHotfixCallback");
	UObject* screen = eom ? eom : FindLiveOwnerOf(s_Handle);
	if (!s_Handle || !screen)
	{
		RVLog::Line("PLAYAGAIN", std::string(via) + " - no end-of-match screen / HandleHotfixCallback");
		return;
	}
	alignas(16) static uint8_t s_Parms[0x20];
	memset(s_Parms, 0, sizeof(s_Parms));
	s_Parms[0] = 1;   // bShouldStartMatchmaking
	void* faultAddr = nullptr; DWORD faultCode = 0;
	if (ForwardCaptureFault(screen, s_Handle, s_Parms, &faultAddr, &faultCode))
	{
		char code[16]; sprintf_s(code, "0x%08lX", faultCode);
		RVLog::Line("PLAYAGAIN", std::string(via) + " - native StartMatchmaking chain faulted " + code +
			" at " + DescribeCodeAddress(faultAddr));
		return;
	}
	s_PlayAgainSearching = true;
	StretchMatchConnectionTimeout();
	mm = FindLiveObject<USheikMatchmakingCallbacks>();
	Say(std::string("PLAYAGAIN ") + via + " - native chain ran for " + std::string(cfg.begin(), cfg.end()) +
		", bIsInMatchmaking=" + ((mm && mm->bIsInMatchmaking) ? "1" : "0"));
}

// ---- Playground queue ---------------------------------------------------------------------
//
// Players asked to wait in Playground while queued for a Battle Royale match (owner, 2026-10-28).
// A bar at the top of the Playground HUD: F3 picks the mode, F2 queues / cancels. Only the party
// leader queues (the native gate refuses anyone else) and the ticket carries the whole party, the
// same as the menu's Play. Members see that their leader does it.
//
// The ticket is the game's own: SheikMatchmakingCallbacks::StartMatchmaking on the LIVE object
// (the old "faults in a match" note was the class default object - see LiveMatchmakingCallbacks).
// In a match world nothing is bound to the found event (the menu's Play button and the end screen
// are), so the travel is driven here: a new FoundGamePlayerSessionId means this client was placed,
// and JoinFoundMatchmakingServer takes it there - for members too, whose leader queued them.
// [PGQUEUE] lines in the log for every step.
namespace PgQueue
{
	struct Mode { const wchar_t* cfg; const wchar_t* label; int team; };
	static const Mode kModes[] = {
		{ L"battleroyale-solo", L"Solos", 1 }, { L"battleroyale-duo", L"Duos", 2 },
		{ L"battleroyale-trio", L"Trios", 3 }, { L"battleroyale-quad", L"Squads", 4 },
	};
	static const int kModeCount = 4;

	static bool s_Searching = false;   // our ticket is live
	static bool s_Joining = false;     // placed - travelling to the match
	static bool s_JoinSeen = false;    // the game called JoinFoundMatchmakingServer itself
	static int s_Mode = 0;
	static ULONGLONG s_StartedAt = 0, s_JoinAt = 0, s_PartyAt = 0, s_MsgUntil = 0;
	static UWorld* s_World = nullptr;
	static std::string s_EntrySession;  // FoundGamePlayerSessionId when this Playground world began
	static int s_StartStatus = -1, s_LastStatus = -1;
	static int s_AutoMode = -1;        // auto-queue (launcher): start this mode at the next chance
	static bool s_Leader = true;
	static int s_PartySize = 1;
	static std::wstring s_Msg;

	static std::string F2S(const FString& s)
	{
		return (s.Data() && s.Count() > 1) ? std::string(s.Data(), s.Data() + s.Count() - 1) : std::string();
	}

	// The live matchmaking object, kept: it lives on the game instance for the whole session. Looking it up
	// every frame (LiveMatchmakingCallbacks walks EVERY object with IsA) crashed the game when F2 cancelled -
	// the green bar's widgets were freed mid-walk and IsA read one (2026-10-28, Client.dll+0x155e95). Now the
	// kept pointer is only checked against its own slot in the object list (fault-guarded), and a new lookup
	// runs at most every 2 s, guarded too.
	static USheikMatchmakingCallbacks* s_Mm = nullptr;
	static int32_t s_MmIndex = -1;
	static ULONGLONG s_MmRetryAt = 0;
	static bool MmStillLiveLeaf(USheikMatchmakingCallbacks* mm, int32_t index)
	{
		__try
		{
			if (!mm || index < 0 || index >= UObject::GetGlobalObjects().Count()) return false;
			UObject* o = UObject::GetGlobalObjects().GetByIndex(index);
			return o == (UObject*)mm && !(o->Flags & 0x60000000);
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}
	static USheikMatchmakingCallbacks* FindMmLeaf()
	{
		__try { return LiveMatchmakingCallbacks(); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
	}
	static int32_t IndexOfLeaf(UObject* o)
	{
		__try { return o ? o->InternalIndex : -1; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	}
	static USheikMatchmakingCallbacks* Mm()
	{
		if (s_Mm && MmStillLiveLeaf(s_Mm, s_MmIndex)) return s_Mm;
		s_Mm = nullptr;
		const ULONGLONG now = GetTickCount64();
		if (now < s_MmRetryAt) return nullptr;
		s_MmRetryAt = now + 2000;
		if (!TicksAreQuiet()) return nullptr;   // a world travel is tearing objects down right now
		USheikMatchmakingCallbacks* found = FindMmLeaf();
		if (found) { s_Mm = found; s_MmIndex = IndexOfLeaf((UObject*)found); }
		return s_Mm;
	}
	static std::string Label(int m) { const std::wstring l(kModes[m].label); return std::string(l.begin(), l.end()); }
	static void Note(const std::wstring& msg) { s_Msg = msg; s_MsgUntil = GetTickCount64() + 5000; }

	static bool OurWindowFocused()
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(GetForegroundWindow(), &pid);
		return pid == GetCurrentProcessId();
	}

	static bool KeyEdge(int vk, bool& was)
	{
		const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
		const bool edge = down && !was;
		was = down;
		return edge;
	}

	static void RefreshParty(ULONGLONG now)
	{
		if (now < s_PartyAt) return;
		s_PartyAt = now + 2000;
		int inParty = 0, isLeader = 0;
		wchar_t pid[128] = {}, lid[128] = {};
		const int size = (ProbeCozmoDll(&inParty, &isLeader, pid, 128, lid, 128) == 1 && inParty)
			? (int)(std::max)((uint64_t)1, CozmoPartyMemberCount()) : 1;
		s_PartySize = (std::min)(size, 4);
		s_Leader = s_PartySize < 2 || isLeader != 0;
		// The menu's rule: a party can't queue a mode smaller than itself.
		while (s_Mode < kModeCount - 1 && kModes[s_Mode].team < s_PartySize) s_Mode++;
	}

	// The game's own green "Matchmaking Queued <mode>  0:00" bar (owner, 2026-10-28: use the bar players
	// already know from the menu). The menu's thin top bar (WBP_Sheik_MatchmakingInfo) when its class is
	// loaded, else the big box the end-of-match screen uses (WBP_Sheik_LargeFormatMatchmakingInfo -
	// always loaded in a match world). Created on this Playground world's viewport; the engine drops it
	// with the world, so a travel never has to touch it. Its own timer reads the live matchmaking
	// object; the time is also pushed from here once a second in case that timer isn't running.
	// The widget's own "F Cancel" prompt is hidden: F is a game key in Playground - F2 cancels.
	static UUserWidget* s_Banner = nullptr;
	static UWorld* s_BannerWorld = nullptr;
	static bool s_BannerLarge = false;
	static ULONGLONG s_BannerTimeAt = 0;

	static bool CallOn(UObject* obj, const char* name, void* parms)
	{
		UFunction* f = FindFunctionOn(obj, name);
		return f && GuardedProcessEvent(obj, f, parms);
	}

	static UClass* BannerClass(bool* large)
	{
		static UClass* s_Thin = nullptr;
		static UClass* s_Large = nullptr;
		if (!s_Thin) s_Thin = UObject::FindObject<UClass>("WidgetBlueprintGeneratedClass WBP_Sheik_MatchmakingInfo.WBP_Sheik_MatchmakingInfo_C");
		if (s_Thin) { *large = false; return s_Thin; }
		if (!s_Large) s_Large = UObject::FindObject<UClass>("WidgetBlueprintGeneratedClass WBP_Sheik_LargeFormatMatchmakingInfo.WBP_Sheik_LargeFormatMatchmakingInfo_C");
		*large = true;
		return s_Large;
	}

	static void PlaceBanner(UUserWidget* wdg, bool large, APlayerController* pc)
	{
		int32_t sx = 0, sy = 0;
		if (pc) pc->GetViewportSize(&sx, &sy);
		if (sx <= 0 || sy <= 0) { sx = 1920; sy = 1080; }
		// Position first: SetPositionInViewport resets the anchors to the top left.
		if (large)
		{
			wdg->SetPositionInViewport(FVector2D((float)sx - sx * 0.02f, (float)sy - sy * 0.04f), true);
			wdg->SetAlignmentInViewport(FVector2D(1.0f, 1.0f));
		}
		else
		{
			wdg->SetPositionInViewport(FVector2D(sx * 0.5f, sy * 0.095f), true);
			wdg->SetAlignmentInViewport(FVector2D(0.5f, 0.0f));
		}
	}

	static UUserWidget* CreateLeaf(UWidgetBlueprintLibrary* lib, UWorld* w, UClass* cls, APlayerController* pc)
	{
		__try { return lib->Create(w, cls, pc); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
	}

	static void ShowBanner(USheikMatchmakingCallbacks* mm, const std::wstring& cfg)
	{
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!w) return;
		if (s_Banner && s_BannerWorld == w) return;
		s_Banner = nullptr;
		bool large = false;
		UClass* cls = BannerClass(&large);
		UWidgetBlueprintLibrary* lib = UObject::FindObject<UWidgetBlueprintLibrary>();
		UGameplayStatics* gs = UObject::FindObject<UGameplayStatics>();
		APlayerController* pc = gs ? gs->GetPlayerController(w, 0) : nullptr;
		if (!cls || !lib || !pc) { RVLog::Line("PGQUEUE", "banner: no widget class / library / player - using the text bar"); return; }
		++t_RVOwnCall;
		UUserWidget* wdg = CreateLeaf(lib, w, cls, pc);
		--t_RVOwnCall;
		if (!wdg) { RVLog::Line("PGQUEUE", "banner: Create failed - using the text bar"); return; }
		// The menu and the end screen hand the widget its matchmaking object; do the same before it constructs.
		*reinterpret_cast<USheikMatchmakingCallbacks**>(reinterpret_cast<uint8_t*>(wdg) + 0x4F8) = mm;
		wdg->AddToViewport(40);
		PlaceBanner(wdg, large, pc);
		CallOn(wdg, "BindToMatchmakingCallbackBroadcasts", nullptr);
		struct { FString cfg; } show{ FString(cfg.c_str()) };
		const bool shown = CallOn(wdg, "ShowMatchmakingWidget", &show);
		struct { bool vis; } prompt{ false };
		CallOn(wdg, "SetPromptVisibility", &prompt);
		s_Banner = wdg; s_BannerWorld = w; s_BannerLarge = large; s_BannerTimeAt = 0;
		RVLog::Line("PGQUEUE", std::string("banner: ") + (large ? "large box" : "top bar") + " shown=" + (shown ? "1" : "0"));
	}

	static void RemoveLeaf(UUserWidget* wdg)
	{
		__try { wdg->RemoveFromParent(); }
		__except (EXCEPTION_EXECUTE_HANDLER) {}
	}

	static void HideBanner()
	{
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		UUserWidget* wdg = s_Banner;
		s_Banner = nullptr;
		if (!wdg || s_BannerWorld != w) return;   // another world: the engine already dropped it
		CallOn(wdg, "ClearTimers", nullptr);
		++t_RVOwnCall;
		RemoveLeaf(wdg);
		--t_RVOwnCall;
	}

	static void TickBanner(ULONGLONG now)
	{
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!s_Banner || s_BannerWorld != w || now < s_BannerTimeAt) return;
		s_BannerTimeAt = now + 1000;
		const ULONGLONG sec = (now - s_StartedAt) / 1000;
		struct { int64_t ticks; } t{ (int64_t)sec * 10000000LL };   // FTimespan: 100 ns ticks
		CallOn(s_Banner, "SetElapsedTime", &t);
	}

	static void Start(USheikMatchmakingCallbacks* mm)
	{
		static UFunction* fn = UObject::FindObject<UFunction>("Function Sheik.SheikMatchmakingCallbacks.StartMatchmaking");
		if (!fn) { RVLog::Line("PGQUEUE", "StartMatchmaking not found"); return; }
		const uint16_t parmsSize = *reinterpret_cast<const uint16_t*>(reinterpret_cast<const unsigned char*>(fn) + 0xB6);
		if (parmsSize != sizeof(USheikMatchmakingCallbacks_StartMatchmaking_Params))
		{
			RVLog::Line("PGQUEUE", "StartMatchmaking parameter block is " + std::to_string(parmsSize) + " bytes - not calling");
			return;
		}
		USheikMatchmakingCallbacks_StartMatchmaking_Params p{};
		p.MatchConfig = FString(kModes[s_Mode].cfg);
		void* faultAddr = nullptr; DWORD faultCode = 0;
		++t_RVOwnCall;
		const int faulted = ForwardCaptureFault(mm, fn, &p, &faultAddr, &faultCode);
		--t_RVOwnCall;
		if (faulted)
		{
			char code[16]; sprintf_s(code, "0x%08lX", faultCode);
			RVLog::Line("PGQUEUE", "start " + Label(s_Mode) + " - StartMatchmaking faulted " + code + " at " + DescribeCodeAddress(faultAddr));
			Note(L"Couldn't queue from Playground - queue from the menu instead");
			return;
		}
		RVLog::Line("PGQUEUE", "start " + Label(s_Mode) + " party=" + std::to_string(s_PartySize) +
			" accepted=" + (p.ReturnValue ? "1" : "0") + " err=" + std::to_string((int)p.Error.ErrorCode) +
			" inMM=" + (mm->bIsInMatchmaking ? "1" : "0") + " status=" + std::to_string((int)mm->LastMatchmakingStatus));
		if (!p.ReturnValue) { Note(L"The queue didn't start - try again in a moment"); return; }
		s_Searching = true;
		s_StartedAt = GetTickCount64();
		s_StartStatus = s_LastStatus = (int)mm->LastMatchmakingStatus;
		ShowBanner(mm, kModes[s_Mode].cfg);
	}

	static void Cancel(USheikMatchmakingCallbacks* mm, const char* why)
	{
		s_Searching = false;
		HideBanner();
		static UFunction* fn = UObject::FindObject<UFunction>("Function Sheik.SheikMatchmakingCallbacks.CancelMatchmaking");
		if (!mm || !fn) { RVLog::Line("PGQUEUE", std::string("cancel (") + why + ") - nothing to call"); return; }
		USheikMatchmakingCallbacks_CancelMatchmaking_Params p{};
		const bool called = GuardedProcessEvent(mm, fn, &p);
		RVLog::Line("PGQUEUE", std::string("cancel (") + why + ") called=" + (called ? "1" : "0") +
			" ok=" + (p.ReturnValue ? "1" : "0"));
	}

	static void Join(USheikMatchmakingCallbacks* mm)
	{
		static UFunction* fn = UObject::FindObject<UFunction>("Function Sheik.SheikMatchmakingCallbacks.JoinFoundMatchmakingServer");
		if (!fn) { RVLog::Line("PGQUEUE", "JoinFoundMatchmakingServer not found"); return; }
		const bool called = GuardedProcessEvent(mm, fn, nullptr);
		RVLog::Line("PGQUEUE", std::string("joining ") + F2S(mm->FoundGameIpPort) + " called=" + (called ? "1" : "0"));
	}

	// Game thread, every frame of a Playground world (from the HUD draw).
	static void Tick(UWorld* w, ULONGLONG now)
	{
		USheikMatchmakingCallbacks* mm = Mm();
		if (!mm) return;
		if (w != s_World)
		{
			s_World = w;
			s_EntrySession = F2S(mm->FoundGamePlayerSessionId);
			s_Searching = s_Joining = s_JoinSeen = false;
			s_LastStatus = (int)mm->LastMatchmakingStatus;
			s_PartyAt = 0;
			s_Banner = nullptr;
		}
		RefreshParty(now);

		static bool s_F2 = false, s_F3 = false, s_F4 = false;
		const bool focused = OurWindowFocused();
		const bool f2 = KeyEdge(VK_F2, s_F2) && focused;
		const bool f3 = KeyEdge(VK_F3, s_F3) && focused;
		const bool f4 = KeyEdge(VK_F4, s_F4) && focused;
		// F4: the next matchmaking region (the launcher's Region picker list) - the launcher saves it on the
		// account, so its own picker shows it too. Not while searching (the ticket already has one), and not
		// in a party where the leader's choice applies.
		if (f4 && !s_Searching && !s_Joining)
		{
			const std::vector<ClientConfig::CustomRegion> regions = ClientConfig::GetMatchRegions();
			if (ClientConfig::MatchRegionLocked()) Note(L"Your party leader's region is used");
			else if (regions.size() > 1)
			{
				const std::string cur = ClientConfig::GetMatchRegionChoice();
				size_t at = 0;
				for (size_t i = 0; i < regions.size(); ++i) if (regions[i].Key == cur) { at = i; break; }
				const ClientConfig::CustomRegion& next = regions[(at + 1) % regions.size()];
				ClientConfig::SetMatchRegionChoice(next.Key);
				Bridge::Send("MMREGION|" + next.Key);
				RVLog::Line("PGQUEUE", "region picked in the game: " + next.Key);
			}
			else Note(L"Region list not loaded yet - is the launcher open?");
		}
		if (!s_Joining)
		{
			if (f3 && !s_Searching && s_Leader)
			{
				do s_Mode = (s_Mode + 1) % kModeCount; while (kModes[s_Mode].team < s_PartySize);
			}
			if (f2)
			{
				if (!s_Leader) Note(L"Only your party leader can queue the party");
				else if (s_Searching) { Cancel(mm, "F2"); Note(L"Queue cancelled"); }
				else if (mm->bIsInMatchmaking) Note(L"Already in a queue");
				else Start(mm);
			}
			// Auto-queue from the launcher: the queued mode, never the one F3 was left on.
			if (s_AutoMode >= 0 && !s_Searching)
			{
				const int want = s_AutoMode;
				s_AutoMode = -1;
				if (!s_Leader) Note(L"Only your party leader can queue the party");
				else if (mm->bIsInMatchmaking) RVLog::Line("AUTOQUEUE", "Playground: already in a queue - left as it is");
				else
				{
					s_Mode = want;
					RVLog::Line("AUTOQUEUE", "Playground: starting the " + Label(s_Mode) + " queue");
					Start(mm);
					Bridge::Send(std::string("AUTOQUEUE_RESULT|") + (s_Searching ? "1" : "0") + "|" + Label(s_Mode) + "|playground");
				}
			}
		}

		const int status = (int)mm->LastMatchmakingStatus;
		if (status != s_LastStatus)
		{
			RVLog::Line("PGQUEUE", "status " + std::to_string(s_LastStatus) + " -> " + std::to_string(status) +
				" inMM=" + (mm->bIsInMatchmaking ? "1" : "0"));
			s_LastStatus = status;
			// 6 Failed / 7 Cancelled / 8 TimedOut on our ticket: back to idle.
			if (s_Searching && !s_Joining && status >= 6 && status <= 8)
			{
				s_Searching = false;
				HideBanner();
				Note(status == 8 ? L"No match found in time - queue again" : L"The queue stopped - queue again");
			}
		}

		// A member whose leader queued the party sees the same bar.
		if (!s_Leader && !s_Joining)
		{
			if (mm->bIsInMatchmaking && !s_Banner)
			{
				s_StartedAt = now;
				const std::string c = F2S(mm->CurrentMatchConfig);
				ShowBanner(mm, std::wstring(c.begin(), c.end()));
			}
			else if (!mm->bIsInMatchmaking && s_Banner) HideBanner();
		}
		TickBanner(now);

		// Placed: a new player session means a ticket (ours or our leader's) put us in a match.
		const std::string session = F2S(mm->FoundGamePlayerSessionId);
		if (!s_Joining && !session.empty() && session != s_EntrySession)
		{
			s_Joining = true;
			s_JoinAt = now + 1500;   // give the game's own travel a moment first
			RVLog::Line("PGQUEUE", "match found " + F2S(mm->FoundGameIpPort) + " (" +
				(s_Searching ? "our ticket" : "party leader's ticket") + ")");
		}
		if (s_Joining && s_JoinAt && now >= s_JoinAt)
		{
			s_JoinAt = 0;
			if (!s_JoinSeen) Join(mm);
		}
	}

	static void Draw(AHUD* hud, ULONGLONG now)
	{
		if (!hud || !hud->Canvas) return;
		const float W = (float)hud->Canvas->SizeX, H = (float)hud->Canvas->SizeY;
		if (W <= 0 || H <= 0) return;
		const float scale = std::clamp(H / 1080.0f, 1.0f, 3.0f);
		USheikMatchmakingCallbacks* mm = Mm();
		std::wstring line;
		FLinearColor color(1.0f, 1.0f, 1.0f, 1.0f);
		if (s_Joining) { line = L"Match found - joining..."; color = FLinearColor(0.35f, 1.0f, 0.35f, 1.0f); }
		else if (s_Searching && s_Banner)
		{
			// The game's green bar shows the mode and time; only our key is drawn.
			const float hx = W * 0.5f - 60.0f * scale, hy = s_BannerLarge ? H * 0.70f : H * 0.165f;
			const FString f(L"[F2] Cancel queue");
			hud->DrawText(f, FLinearColor(0.0f, 0.0f, 0.0f, 0.8f), hx + scale, hy + scale, nullptr, scale, false);
			hud->DrawText(f, FLinearColor(1.0f, 1.0f, 1.0f, 1.0f), hx, hy, nullptr, scale, false);
			return;
		}
		else if (!s_Leader && s_Banner) return;   // the member sees the game's bar
		else if (s_Searching)
		{
			const ULONGLONG sec = (now - s_StartedAt) / 1000;
			wchar_t t[32]; swprintf_s(t, L"%llu:%02llu", sec / 60, sec % 60);
			line = std::wstring(L"Searching for a ") + kModes[s_Mode].label + L" match...  " + t + L"      [F2] Cancel";
			color = FLinearColor(1.0f, 0.85f, 0.2f, 1.0f);
		}
		else if (!s_Leader)
			line = (mm && mm->bIsInMatchmaking) ? L"Your party leader queued the party - you'll go together"
			                                    : L"Your party leader can queue the party from here";
		else
			line = std::wstring(L"Queue for a match:  < ") + kModes[s_Mode].label + L" >      [F2] Queue    [F3] Mode";
		// The matchmaking region, under the bar while not queued (F4 switches it, read-only in a party).
		std::wstring regionLine;
		if (!s_Searching && !s_Joining)
		{
			const std::string cur = ClientConfig::GetMatchRegionChoice();
			std::wstring label = L"Auto";
			for (const auto& r : ClientConfig::GetMatchRegions()) if (r.Key == cur) { label = r.Label; break; }
			regionLine = L"Region: " + label + (ClientConfig::MatchRegionLocked() ? L"  (party leader's)" : L"      [F4] Change");
		}
		const bool msg = now < s_MsgUntil && !s_Msg.empty();
		const float x = W * 0.5f - 270.0f * scale, y = H * 0.07f, rowH = 22.0f * scale;
		static UWorld* s_LoggedWorld = nullptr;
		if (s_LoggedWorld != s_World)
		{
			s_LoggedWorld = s_World;
			char b[160];
			sprintf_s(b, "bar drawn: canvas %.0fx%.0f at %.0f,%.0f scale %.2f hud=%s", W, H, x, y, scale, hud->GetName().c_str());
			RVLog::Line("PGQUEUE", b);
		}
		const float rows = 1.0f + (regionLine.empty() ? 0.0f : 1.0f) + (msg ? 1.0f : 0.0f);
		hud->DrawRect(FLinearColor(0.0f, 0.0f, 0.0f, 0.45f), x - 10.0f * scale, y - 5.0f * scale, 560.0f * scale, rowH * rows + 8.0f * scale);
		auto text = [&](const std::wstring& s, const FLinearColor& c, float ty) {
			const FString f(s.c_str());
			hud->DrawText(f, FLinearColor(0.0f, 0.0f, 0.0f, 0.8f), x + scale, ty + scale, nullptr, scale, false);
			hud->DrawText(f, c, x, ty, nullptr, scale, false);
		};
		text(line, color, y);
		float ny = y + rowH;
		if (!regionLine.empty()) { text(regionLine, FLinearColor(0.75f, 0.85f, 1.0f, 1.0f), ny); ny += rowH; }
		if (msg) text(s_Msg, FLinearColor(0.85f, 0.85f, 0.85f, 1.0f), ny);
	}

	// From the ProcessEvent post-call: the HUD of a Playground world draws the bar and runs the queue.
	static void OnPost(UObject* obj, UFunction* fn)
	{
		static UFunction* s_HudDraw = nullptr;
		static ULONGLONG s_Retry = 0;
		if (!s_HudDraw)
		{
			const ULONGLONG now = GetTickCount64();
			if (now < s_Retry) return;
			s_Retry = now + 5000;
			s_HudDraw = UObject::FindObject<UFunction>("Function BP_InGameHUD.BP_InGameHUD_C.ReceiveDrawHUD");
			if (!s_HudDraw) return;
		}
		if (fn != s_HudDraw || !obj || !TicksAreQuiet()) return;
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!w || !IsPlaygroundWorld()) return;
		const ULONGLONG now = GetTickCount64();
		Tick(w, now);
		Draw(static_cast<AHUD*>(obj), now);
	}

	// Job tick (every 0.5 s): left Playground while our ticket was live and not for the match -> cancel,
	// so no ghost ticket pulls the player out of the menu (or another match) later.
	static void WatchWorld()
	{
		if (!s_Searching || s_Joining || s_JoinSeen) return;
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (w == s_World) return;
		USheikMatchmakingCallbacks* mm = Mm();
		s_Banner = nullptr;   // that world's viewport is gone with it
		// Placed and travelling (the game's own found flow ran - test 2026-10-28): nothing to cancel.
		if (mm && ((int)mm->LastMatchmakingStatus == 5 || F2S(mm->FoundGamePlayerSessionId) != s_EntrySession))
		{
			s_Searching = false;
			RVLog::Line("PGQUEUE", "travelled to the match " + F2S(mm->FoundGameIpPort));
			return;
		}
		Cancel(mm, "left Playground");
	}

	static void NoteJoinCalled() { if (s_Searching || s_Joining) { s_JoinSeen = true; s_Searching = false; } }

	// Auto-queue: the mode index for a config, -1 = not a Playground-queue mode.
	static int ModeOf(const std::string& cfg)
	{
		for (int i = 0; i < kModeCount; ++i)
		{
			const std::wstring w(kModes[i].cfg);
			if (cfg == std::string(w.begin(), w.end())) return i;
		}
		return -1;
	}
	static void QueueAuto(int mode) { s_AutoMode = mode; }
}

// ---- Auto-queue (launcher "Queue me for the next match", owner 2026-10-29) -------------------
//
// The backend held the player's place and says a lobby takes them now; the launcher sends
// AUTOQUEUE|<config>|<region> over the bridge (the game may still be starting). Matchmaking starts in
// THAT mode - never the menu's current pick: from the menu with the game's own StartMatchmaking once the
// frontend has settled, from Playground through the Playground queue (PgQueue, same mode). In a real
// match it waits until the player is back in the menu. The launcher hears AUTOQUEUE_RESULT|1/0|<mode>|<why>.
namespace AutoQueue
{
	static SRWLOCK s_Lock = SRWLOCK_INIT;
	static std::string s_Cfg;            // under s_Lock
	static volatile LONG s_Pending = 0;
	static ULONGLONG s_Since = 0, s_FrontendSince = 0, s_NextLook = 0;
	static const ULONGLONG kGiveUpMs = 5 * 60 * 1000;   // the game never reached the menu (stuck boot)

	static std::string F2S(const FString& s)
	{
		return (s.Data() && s.Count() > 1) ? std::string(s.Data(), s.Data() + s.Count() - 1) : std::string();
	}
	static void Finish(bool ok, const std::string& cfg, const std::string& why)
	{
		InterlockedExchange(&s_Pending, 0);
		s_FrontendSince = 0;
		RVLog::Line("AUTOQUEUE", std::string(ok ? "started " : "not started ") + cfg + " - " + why);
		Bridge::Send(std::string("AUTOQUEUE_RESULT|") + (ok ? "1" : "0") + "|" + cfg + "|" + why);
	}

	// Game thread (job tick, every 0.5 s - menu, Playground and match alike).
	static void Tick()
	{
		if (!InterlockedCompareExchange(&s_Pending, 0, 0)) return;
		std::string cfg;
		AcquireSRWLockShared(&s_Lock);
		cfg = s_Cfg;
		ReleaseSRWLockShared(&s_Lock);
		const ULONGLONG now = GetTickCount64();
		if (now - s_Since > kGiveUpMs) { Finish(false, cfg, "the game did not reach the menu in time"); return; }
		if (now < s_NextLook || !TicksAreQuiet()) return;
		s_NextLook = now + 1000;
		if (InMatchWorld())
		{
			s_FrontendSince = 0;
			if (IsPlaygroundWorld())
			{
				InterlockedExchange(&s_Pending, 0);
				PgQueue::QueueAuto(PgQueue::ModeOf(cfg));   // its own result line once it has started
				RVLog::Line("AUTOQUEUE", "in Playground - handed " + cfg + " to the Playground queue");
			}
			return;   // a real match: matchmaking waits until the player is back in the menu
		}
		// The frontend is up when the Social Settings widget and the live matchmaking object exist (the
		// same check the custom-match self-test waits on); then a few seconds for the menus to settle.
		auto* mm = LiveMatchmakingCallbacks();
		if (!mm || !FindRunningByClassName("WBP_Sheik_Social_Settings_C")) { s_FrontendSince = 0; return; }
		if (!s_FrontendSince) { s_FrontendSince = now; RVLog::Line("AUTOQUEUE", "menu is up - starting " + cfg + " shortly"); }
		if (now - s_FrontendSince < 4000) return;
		if (mm->bIsInMatchmaking)
		{
			const std::string cur = F2S(mm->CurrentMatchConfig);
			Finish(cur == cfg, cfg, cur == cfg ? "already matchmaking in this mode" : "already in a queue for " + cur);
			return;
		}
		const bool ok = NativeStartMatchmaking(cfg, "", 0, false, false);
		RVLog::Line("AUTOQUEUE", "menu mode now " + F2S(mm->CurrentMatchConfig));
		Finish(ok, cfg, ok ? "menu" : "the game refused to start matchmaking");
	}
}

// Bridge thread: AUTOQUEUE|<config>|<region> parked for the game thread. Only the four BR modes.
void RVQueueAutoMatch(const std::string& config, const std::string& region)
{
	if (PgQueue::ModeOf(config) < 0)
	{
		RVLog::Line("AUTOQUEUE", "refused unknown mode '" + config + "'");
		Bridge::Send("AUTOQUEUE_RESULT|0|" + config + "|unknown mode");
		return;
	}
	AcquireSRWLockExclusive(&AutoQueue::s_Lock);
	AutoQueue::s_Cfg = config;
	ReleaseSRWLockExclusive(&AutoQueue::s_Lock);
	AutoQueue::s_Since = GetTickCount64();
	AutoQueue::s_FrontendSince = 0;
	AutoQueue::s_NextLook = 0;
	InterlockedExchange(&AutoQueue::s_Pending, 1);
	RVLog::Line("AUTOQUEUE", "queued " + config + " region=" + region + " - waiting for the menu or Playground");
}
void RVCancelAutoMatch()
{
	if (InterlockedExchange(&AutoQueue::s_Pending, 0)) RVLog::Line("AUTOQUEUE", "cancelled by the launcher");
}


// Debug / admin / cheat console commands (ExecSetHealth, RequestSpawnBots, God, ...): the console runs
// them through ProcessEvent. Most do nothing in the retail game (their code was removed) and the rest
// are refused by the servers, but every attempt is reported to the launcher (DEBUGCMD|name), which
// passes it to the backend - the admin panel's "Blocked commands" page. The command still runs as
// before (harmless). Settings-style Debug functions (sensitivity / invert) are not reported.
static bool IsDebugConsoleCommand(const std::string& f, UObject* obj)
{
	if (f.size() < 6) return false;
	// Exec functions the game's own menus call (lobby downloads) - not something a player typed. The
	// backend drops these too (bans.js GAME_INTERNAL_EXECS), for players on older Client.dll builds.
	static const std::unordered_set<std::string> kGameInternal = {
		"ExecDownloadProgressionDataTitleStorage", "ExecTitleCard_DownloadTitleCardLoadout", "ExecTitleCard_UploadTitleCardLoadout",
	};
	if (kGameInternal.count(f)) return false;
	// "Exec" / "Debug" + a capital letter: ExecSetHealth yes, ExecuteUbergraph / ExecuteMove no.
	if (f.rfind("Exec", 0) == 0) return isupper((unsigned char)f[4]) != 0;
	if (f.rfind("Debug", 0) == 0 && isupper((unsigned char)f[5]))
		return f.find("Sensitivity") == std::string::npos && f.find("Invert") == std::string::npos
			&& f.rfind("DebugOnly", 0) != 0 && f != "DebugSetShouldAutoClimb";   // menu / settings helpers
	static const std::unordered_set<std::string> kNames = {
		"RequestSpawnBot", "RequestSpawnBots", "RequestSpawnBotTeams", "RequestSpawnBotsWithTree", "RequestSpawnBotWithTree",
		"RequestLevelRestart", "RequestDestroyBot", "RequestTriggerNearestEvent", "RequestSkipWaitForPlayers",
		"RequestChangeOnlyUseDemoRingsFlag", "TriggerAISpawnersOfTag", "RescueMe", "DownTeammate", "SetDebugMoveTier",
		"SetInfiniteHealth", "SetInfiniteStamina", "SetAllToFollowMe", "StopAllScriptedPlayers",
	};
	if (kNames.count(f)) return true;
	// Engine cheat manager (God, Fly, Ghost, Teleport, Slomo, ...) - only exists if someone enabled cheats.
	return obj && obj->Class && std::string(obj->Class->GetName()).find("CheatManager") != std::string::npos
		&& f.rfind("Receive", 0) != 0;
}

static void ClearTeammateHudLinks(const char* why, bool all);   // GC crash guard, defined below
// Moderator spectate, "real HUD": the watched character is made this game's own character LOCALLY
// (ClientRestart, like getting your own character) so the game builds its real HUD for it. Nothing is
// sent for it: every Server* call on that character or its components is dropped here (the server would
// refuse them anyway - it isn't ours). Spectator's game only.
// Leaving a replay can be triggered from the GAME's own menu, which arrives through ProcessEvent
// further down - so the flag and the two functions it needs are declared up here, before it.
static bool g_ReplayLeaving = false;      // the exit is already running - do not start it twice
static void QuietOurTicksFor(unsigned long long ms);   // defined with the tick body, used before it
static bool g_ClearedMapOptionsAtLoad = false;       // DllMain stripped the black-screen map override
static ULONGLONG g_TickQuietUntil = 0;                 // a world travel is in flight: everything of ours stands down

// Declared at the top of the file: anything of ours that touches live game objects asks this
// first. While a world is being torn down the objects are half gone and reading them has raced
// FAsyncPurge (the GC thread).
static bool TicksAreQuiet() { return GetTickCount64() >= g_TickQuietUntil; }
static bool g_ReplayLeaveWanted = false;  // the game's menu asked to leave; the game thread does it

// ---- the replay's KO feed -------------------------------------------------------------------
// A knockout reaches the client as the game's own HUD event, which names BOTH players - the one who
// did it as well as the one who went down. It is the only place a replay can learn who did it: the
// character itself only knows that it is out. What the event says is remembered here for a few
// seconds and matched to the character's state changing (the telemetry tick), so the feed reads
// "Alice knocked out Bob" and still reads "Bob was knocked out" when no event arrives.
struct ReplayKo { std::string victim, by, how; int atSec; };
static SRWLOCK g_ReplayKoLock = SRWLOCK_INIT;
static std::vector<ReplayKo> g_ReplayKoPending;
static std::map<std::string, std::pair<std::string, ULONGLONG>> g_ReplayLastAttacker;   // victim -> who, when

static void ReplayKoNote(const std::string& victim, const std::string& by, const std::string& how, int atSec)
{
	if (victim.empty()) return;
	AcquireSRWLockExclusive(&g_ReplayKoLock);
	if (g_ReplayKoPending.size() < 64) g_ReplayKoPending.push_back({ victim, by, how, atSec });
	ReleaseSRWLockExclusive(&g_ReplayKoLock);
}

// A name off a PlayerState (PlayerNamePrivate @ +0x300), with the pointer itself treated as
// untrustworthy - this runs on whatever the game handed us inside an event.
static void ReplayKoNameLeaf(void* ps, char* out, size_t cap)
{
	out[0] = 0;
	if (!ps) return;
	__try
	{
		struct FStringLayout { wchar_t* Data; int32_t Count; int32_t Max; };
		auto* f = reinterpret_cast<FStringLayout*>(reinterpret_cast<uint8_t*>(ps) + 0x300);
		if (!f->Data || f->Count <= 1) return;
		WideCharToMultiByte(CP_UTF8, 0, f->Data, -1, out, (int)cap, nullptr, nullptr);
		out[cap - 1] = 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; }
}

// FIGKnockOutData: AttackingPlayer at +0x00 and VictimPlayer at +0x08, both weak pointers (an index
// and a serial, not an address), so each is resolved through the object table and checked before it
// is read - the same care every other walk of that table takes here.
static void ReplayKnockoutNamesLeaf(void* parms, char* victim, char* attacker)
{
	victim[0] = attacker[0] = 0;
	__try
	{
		struct Weak { int32_t Index, Serial; };
		auto* att = reinterpret_cast<Weak*>(reinterpret_cast<uint8_t*>(parms) + 0x00);
		auto* vic = reinterpret_cast<Weak*>(reinterpret_cast<uint8_t*>(parms) + 0x08);
		auto resolve = [](int32_t idx) -> UObject*
		{
			if (idx <= 0 || idx >= UObject::GetGlobalObjects().Count()) return nullptr;
			UObject* o = UObject::GetGlobalObjects().GetByIndex(idx);
			return (o && !(o->Flags & 0x60000000) && o->Class) ? o : nullptr;
		};
		ReplayKoNameLeaf(resolve(vic->Index), victim, 80);
		ReplayKoNameLeaf(resolve(att->Index), attacker, 80);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { victim[0] = attacker[0] = 0; }
}
static bool ReplayActiveLeaf();
static void ReplayLeave();
static void SpecClickBlockTick(bool spectating);   // the replay HUD needs the game window hooked
static void ReplayWindowTitleTick();               // a replay window's title bar names the match

static AActor* g_SpecBorrowed = nullptr;
static APlayerController* g_SpecPc = nullptr;
static float g_SpecRotPitch = 0.f, g_SpecRotYaw = 0.f;
static bool g_SpecRotHave = false;
// Pockets / pods written into the borrowed character but the game's HUD only redraws them when the
// character is taken over again (switching away and back showed them). So after such a change the same
// character is taken over again (TickSpectatorCamera, at most every 0.75 s) - the HUD is rebuilt from it.
// Also once right after switching to a player, when their data has been written (no leftovers shown).
static ULONGLONG g_SpecHudDirtyAt = 0;
// A rebuild right after a change sometimes caught the stash animation half done (the pocket stayed old
// until the next switch): every change-driven rebuild is followed by one more ~1.5 s later.
static ULONGLONG g_SpecHudRecheckAt = 0;
// Pod counters (Core / Arms / Legs): the HUD's WBP_Sheik_StatSlot_Combined widgets only change on the
// game's "Sheik mod value changed" event, which the borrowed character never fires here. The levels come
// with the HUD data (the game's own spectator values); each widget gets its own one through the handler
// that event calls (one combined widget holds all three counts: called once per stat). Pushed when they
// change and after the HUD is rebuilt.
static float g_SpecPods[3] = { -1.f, -1.f, -1.f };   // arms, core, legs
// Pockets: the HUD's pocket widget (WBP_Sheik_Inventory) is pointed at the watched character and told to
// redraw every slot (its own UpdateCharacterBinding_cb + RefreshAllSlots) after each pocket change - no
// HUD rebuild, so no camera jump. (Rebuilding the HUD on the same character left a pocket old until the
// next switch.)
static bool g_SpecInvPending = false;
// Safe walk over the game's object list. The SDK's FindObjects calls IsA on every entry - in a busy match
// one being destroyed at that moment has a garbage class and the game crashed (2026-10-05, team modes).
// Every read here is guarded; a broken or dying entry is skipped.
static int32_t SpecObjectCount()
{
	__try { return UObject::GetGlobalObjects().Count(); }
	__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// The object at i if it is alive and of class `cls` exactly (cls null = any), else null.
static UObject* SpecObjectAtLeaf(int32_t i, UClass* cls)
{
	__try
	{
		UObject* o = UObject::GetGlobalObjects().GetByIndex(i);
		if (!o || (o->Flags & 0x60000000) || !o->Class) return nullptr;
		if (cls && o->Class != cls) return nullptr;
		volatile void* touch = o->Class->Class;   // the class itself must be readable
		(void)touch;
		return o;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
static bool SpecIsALeaf(UObject* o, UClass* cls)
{
	__try { return o && cls && o->IsA(cls); }
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool g_SpecInvCacheReset = false;   // set on every switch: the HUD (and its pocket widget) is new
// Only widgets that are really on screen are touched. Not: the class default (RF_ClassDefaultObject 0x10),
// the TEMPLATES inside the HUD blueprint (RF_ArchetypeObject 0x20 - "WBP_Sheik_Stats_C:WidgetTree.
// WBP_Sheik_StatSlot_Combined", no world) - changing those corrupted every HUD built from them later and
// crashed the game on a worker thread (2026-10-05, worse in team modes) - or dying objects (0x60000000).
static constexpr int32_t kSpecNotALiveWidget = 0x10 | 0x20 | 0x60000000;
// A template inside a blueprint: one of its outers is a class. Live HUD widgets never are.
static bool SpecIsTemplateLeaf(UObject* o)
{
	__try
	{
		UClass* classClass = UClass::StaticClass();
		int depth = 0;
		for (UObject* x = o ? o->Outer : nullptr; x && depth < 12; x = x->Outer, depth++)
			if (x->Class && (x->Class == classClass || x->IsA(classClass))) return true;
		return false;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}
// Still the same live object? Its slot in the game's object list must still hold it (a destroyed widget's
// memory is freed - reading it crashed the game when switching players, 2026-10-05).
// Playground: the game's party roster badge (WBP_Sheik_TeammateInfo_Playground, top left) lists the
// Cozmo party - a solo player is listed as their own PC name (2026-10-28: "DESKTOP-PC" on a solo
// player's screen). It is only collapsed in the ProcessEvent path, when it fires an event; a badge that
// stays idle after it is built stayed on screen. Every 3 s in Playground the live ones are collapsed:
// a guarded walk comparing the class pointer only, never the class default, a blueprint template or a
// dying object (the 2026-10-05 widget-scan rules above).
static int WidgetVisibilityLeaf(UObject* o)
{
	__try { return reinterpret_cast<const uint8_t*>(o)[0xC3]; }   // UWidget::Visibility
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static void TickPlaygroundBadgeSweep(ULONGLONG now)
{
	static ULONGLONG s_Next = 0;
	if (now < s_Next) return;
	s_Next = now + 3000;
	if (!TicksAreQuiet() || !IsPlaygroundWorld()) return;
	static UClass* s_Cls = nullptr;
	if (!s_Cls)
		s_Cls = UObject::FindObject<UClass>(
			"WidgetBlueprintGeneratedClass WBP_Sheik_TeammateInfo_Playground.WBP_Sheik_TeammateInfo_Playground_C");
	static UFunction* s_SetVis = UObject::FindObject<UFunction>("Function UMG.Widget.SetVisibility");
	if (!s_Cls || !s_SetVis) return;
	int hidden = 0;
	const int32_t n = SpecObjectCount();
	for (int32_t i = 0; i < n; ++i)
	{
		UObject* o = SpecObjectAtLeaf(i, s_Cls);
		if (!o || (o->Flags & kSpecNotALiveWidget) || SpecIsTemplateLeaf(o)) continue;
		const int vis = WidgetVisibilityLeaf(o);
		if (vis < 0 || vis == 1) continue;   // unreadable / already Collapsed
		struct { uint8_t InVisibility; } p{ 1 };
		if (GuardedProcessEvent(o, s_SetVis, &p)) hidden++;
	}
	if (hidden) RVLog::Line("BADGE", "collapsed " + std::to_string(hidden) + " Playground party badge(s) left on screen");
}

static bool SpecObjectAliveLeaf(UObject* o, int32_t index)
{
	__try
	{
		if (!o || index < 0) return false;
		if (UObject::GetGlobalObjects().GetByIndex(index) != o) return false;
		return !(o->Flags & 0x60000000);   // RF_BeginDestroyed | RF_FinishDestroyed
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool InvWidgetRefreshLeaf(UObject* w, UFunction* bind, UFunction* refresh, AActor* ch)
{
	__try
	{
		if (bind) { uint8_t p[16] = {}; *(AActor**)p = ch; w->ProcessEvent(bind, p); }
		if (refresh) { uint8_t p[16] = {}; w->ProcessEvent(refresh, p); }
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static void RefreshInventoryWidgets()
{
	static UFunction* s_Bind = nullptr;
	static UFunction* s_Refresh = nullptr;
	static UClass* s_Cls = nullptr;
	if (!s_Bind) s_Bind = UObject::FindObject<UFunction>("Function WBP_Sheik_Inventory.WBP_Sheik_Inventory_C.UpdateCharacterBinding_cb");
	if (!s_Refresh) s_Refresh = UObject::FindObject<UFunction>("Function WBP_Sheik_Inventory.WBP_Sheik_Inventory_C.RefreshAllSlots");
	if (!s_Cls) s_Cls = UObject::FindClass("WidgetBlueprintGeneratedClass WBP_Sheik_Inventory.WBP_Sheik_Inventory_C");
	if (!s_Cls || !s_Refresh || !g_SpecBorrowed) { Say("spectate: pocket widget not found"); return; }
	// Instances are cached with their object-list slot; rescanned on a switch or when one is gone.
	static std::vector<std::pair<UObject*, int32_t>> s_Widgets;
	bool stale = s_Widgets.empty() || g_SpecInvCacheReset;
	g_SpecInvCacheReset = false;
	for (auto& w : s_Widgets) if (!SpecObjectAliveLeaf(w.first, w.second)) { stale = true; break; }
	if (stale)
	{
		s_Widgets.clear();
		const int32_t count = SpecObjectCount();
		for (int32_t i = 0; i < count; i++)
		{
			UObject* o = SpecObjectAtLeaf(i, s_Cls);
			if (o && !(o->Flags & kSpecNotALiveWidget) && !SpecIsTemplateLeaf(o)) s_Widgets.push_back({ o, i });
		}
	}
	for (auto& w : s_Widgets) if (SpecObjectAliveLeaf(w.first, w.second)) InvWidgetRefreshLeaf(w.first, s_Bind, s_Refresh, g_SpecBorrowed);
}
static bool g_SpecPodsPending = false;
static bool PodWidgetCallLeaf(UObject* w, UFunction* fn, uint8_t type, float value)
{
	__try
	{
		uint8_t p[8] = {};
		p[0] = type; *(float*)(p + 4) = value;
		w->ProcessEvent(fn, p);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// The pod widget's handler doesn't change what it shows, so its own fields are set directly: the stored
// counts (Core 0x50C / Arms 0x510 / Legs 0x514), the count texts (CoreCount 0x448 / ArmsCount 0x438 /
// LegsCount 0x468) and its SetPips (the level bar under the counters).
static bool PodWidgetCountsLeaf(UObject* w, int core, int arms, int legs, UFunction* setPips)
{
	__try
	{
		*(int32_t*)((uint8_t*)w + 0x50C) = core;
		*(int32_t*)((uint8_t*)w + 0x510) = arms;
		*(int32_t*)((uint8_t*)w + 0x514) = legs;
		if (setPips) { uint8_t p[16] = {}; w->ProcessEvent(setPips, p); }
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static void PodWidgetText(UObject* w, size_t off, int value, UKismetTextLibrary* ktl)
{
	UTextBlock* tb = *(UTextBlock**)((uint8_t*)w + off);
	if (!tb || !ktl || !tb->IsA(UTextBlock::StaticClass())) return;
	tb->SetText(ktl->Conv_StringToText(FString(std::to_wstring(value).c_str())));
}
static void PushPodsToHud()
{
	static UFunction* s_Fn = nullptr;
	static UClass* s_Cls = nullptr;
	if (!s_Fn) s_Fn = UObject::FindObject<UFunction>("Function WBP_Sheik_StatSlot_Combined.WBP_Sheik_StatSlot_Combined_C.On Sheik Mod Value Changed Cb");
	if (!s_Cls) s_Cls = UObject::FindClass("WidgetBlueprintGeneratedClass WBP_Sheik_StatSlot_Combined.WBP_Sheik_StatSlot_Combined_C");
	if (!s_Fn || !s_Cls) { Say("spectate: pod counter widget not found"); return; }
	int n = 0;
	const int32_t count = SpecObjectCount();
	for (int32_t i = 0; i < count; i++)
	{
		UObject* o = SpecObjectAtLeaf(i, s_Cls);
		if (!o || (o->Flags & kSpecNotALiveWidget) || SpecIsTemplateLeaf(o)) continue;
		// ESheikModValueType: Core 1, Arms 2, Legs 3
		n += PodWidgetCallLeaf(o, s_Fn, 1, g_SpecPods[1]) + PodWidgetCallLeaf(o, s_Fn, 2, g_SpecPods[0]) + PodWidgetCallLeaf(o, s_Fn, 3, g_SpecPods[2]);
		static UFunction* s_SetPips = UObject::FindObject<UFunction>("Function WBP_Sheik_StatSlot_Combined.WBP_Sheik_StatSlot_Combined_C.SetPips");
		static UKismetTextLibrary* s_Ktl = UObject::FindObject<UKismetTextLibrary>();
		const int core = (int)g_SpecPods[1], arms = (int)g_SpecPods[0], legs = (int)g_SpecPods[2];
		if (PodWidgetCountsLeaf(o, core, arms, legs, s_SetPips))
		{
			PodWidgetText(o, 0x448, core, s_Ktl);
			PodWidgetText(o, 0x438, arms, s_Ktl);
			PodWidgetText(o, 0x468, legs, s_Ktl);
		}
	}

}

// What the server only sends to the watched player's own game (inventory, special moves, stats / pods)
// arrives as RVSPEC lines (Server.dll SpectatorHudTick) and is written into the borrowed character here,
// followed by the game's own OnRep_ refresh - so the real HUD shows it as it would for its owner.
static void** SpecGMalloc() { return *reinterpret_cast<void***>(reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + 0x56d33e0); }
static void* SpecAlloc(size_t bytes)
{
	void** g = SpecGMalloc();
	if (!g || !*g) return nullptr;
	auto fn = *reinterpret_cast<void*(__fastcall**)(void*, size_t, uint32_t)>(reinterpret_cast<uint8_t*>(*g) + 0x10);
	void* p = fn(g, bytes, 0);
	if (p) memset(p, 0, bytes);
	return p;
}
static void SpecFree(void* ptr)
{
	void** g = SpecGMalloc();
	if (!g || !*g || !ptr) return;
	auto fn = *reinterpret_cast<void(__fastcall**)(void*, void*)>(reinterpret_cast<uint8_t*>(*g) + 0x30);
	fn(g, ptr);
}
// Grows an engine TArray (raw: data, count, max) to n elements of elemSize bytes; new ones zeroed.
static bool SpecGrowArray(void* arr, int n, size_t elemSize)
{
	struct Raw { uint8_t* data; int32_t count, max; };
	Raw* a = (Raw*)arr;
	if (a->count >= n && a->data) return true;
	uint8_t* nd = (uint8_t*)SpecAlloc((size_t)n * elemSize);
	if (!nd) return false;
	if (a->data && a->count > 0) memcpy(nd, a->data, (size_t)a->count * elemSize);
	uint8_t* old = a->data;
	a->data = nd; a->count = n; a->max = n;
	if (old) SpecFree(old);
	return true;
}
// Item classes / move montages by object name (one scan, again at most every 5 s for a missing name).
static UObject* SpecFindByName(const std::string& n)
{
	static std::unordered_map<std::string, UObject*> s_Map;
	static ULONGLONG s_LastScan = 0;
	if (n.empty() || n == "None") return nullptr;
	auto it = s_Map.find(n);
	if (it != s_Map.end()) return it->second;
	const ULONGLONG now = GetTickCount64();
	if (s_LastScan && now - s_LastScan < 5000) return nullptr;
	s_LastScan = now;
	UClass* classClass = UClass::StaticClass();
	static UClass* s_MontageClass = nullptr;
	const int32_t count = SpecObjectCount();
	for (int32_t i = 0; i < count; i++)
	{
		UObject* o = SpecObjectAtLeaf(i, nullptr);
		if (!o) continue;
		bool want = false;
		if (SpecIsALeaf(o, classClass))
		{
			want = true;
			if (!s_MontageClass && o->GetName() == "IGMoveMontage") s_MontageClass = (UClass*)o;
		}
		else if (s_MontageClass && SpecIsALeaf(o, s_MontageClass)) want = true;
		if (!want) continue;
		const std::string nm = o->GetName();
		if (!nm.empty() && nm.rfind("Default__", 0) != 0) s_Map.emplace(nm, o);
	}
	it = s_Map.find(n);
	return it == s_Map.end() ? nullptr : it->second;
}
struct SpecFns { UFunction *invRep, *one, *two, *statsRep, *slotEvent, *invUpdated; };
static const SpecFns& SpecFunctions()
{
	static SpecFns f{};
	static bool s_Done = false;
	if (!s_Done)
	{
		s_Done = true;
		f.invRep = UObject::FindObject<UFunction>("Function IGActorSystem.IGInventory.OnRep_Inventory");
		f.one = UObject::FindObject<UFunction>("Function IGActorSystem.IGMovesetComponent.OnRep_SpecialOne");
		f.two = UObject::FindObject<UFunction>("Function IGActorSystem.IGMovesetComponent.OnRep_SpecialTwo");
		f.statsRep = UObject::FindObject<UFunction>("Function IGActorSystem.IGActorModValueManager.OnRep_ModifiedCharacterStats");
		f.slotEvent = UObject::FindObject<UFunction>("Function IGActorSystem.IGInventory.TriggerSlotUpdateEvent");
		f.invUpdated = UObject::FindObject<UFunction>("Function IGActorSystem.IGInventory.HandleInventoryUpdated");
		Say(std::string("spectate: real HUD refresh functions ") + (f.invRep ? "inv " : "-inv ") + (f.one ? "moves " : "-moves ") + (f.statsRep ? "stats " : "-stats ")
			+ (f.slotEvent ? "slotevent " : "-slotevent ") + (f.invUpdated ? "invupdated" : "-invupdated"));
	}
	return f;
}
static void SpecCall(UObject* o, UFunction* fn) { uint8_t parms[16] = {}; if (o && fn) o->ProcessEvent(fn, parms); }
struct SpecInvItem { UClass* cls; int dur, type, param; };
// Returns a bit per slot that changed (0 = none), -1 on a fault. The pocket icons listen to the per-slot
// event (TriggerSlotUpdateEvent) the owner's game gets, so that is fired for each changed slot too.
static int WriteBorrowedInventoryLeaf(AActor* ch, const SpecInvItem* items, UFunction* rep, UFunction* slotEvent, UFunction* updated)
{
	__try
	{
		UIGInventory* inv = ((AIGCharacter*)ch)->Inventory;
		if (!inv || !SpecGrowArray(&inv->Inventory, 5, sizeof(FIGInventoryItem))) return -1;
		// The owner's game shows its pockets from LocalInventory (its own instant copy) - both are filled.
		if (!SpecGrowArray(&inv->LocalInventory, 5, sizeof(FIGInventoryItem))) return -1;
		int changed = 0;
		for (int s = 0; s < 5; s++)
		{
			for (int which = 0; which < 2; which++)
			{
				FIGInventoryItem& it = which ? inv->LocalInventory[s] : inv->Inventory[s];
				if (it.ItemClass != items[s].cls || it.CurrentDurability != items[s].dur || (int)it.ItemType != items[s].type || it.IntParam != items[s].param)
				{
					it.ItemClass = items[s].cls; it.CurrentDurability = items[s].dur;
					it.ItemType = (EIGItemType)items[s].type; it.IntParam = items[s].param;
					changed |= 1 << s;
				}
			}
		}
		// Hand empty on the server: no item in hand here either (it stayed on the last one held).
		if (!items[0].cls && inv->ItemInHand) { inv->ItemInHand = nullptr; changed |= 1; }
		if (changed)
		{
			SpecCall(inv, rep);
			for (int s = 0; s < 5; s++)
				if ((changed & (1 << s)) && slotEvent) { uint8_t p[16] = {}; p[0] = (uint8_t)s; p[1] = 1; inv->ProcessEvent(slotEvent, p); }
			SpecCall(inv, updated);
		}
		return changed;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static bool WriteBorrowedMovesLeaf(AActor* ch, UObject* m1, int t1, UObject* m2, int t2, UFunction* rep1, UFunction* rep2)
{
	__try
	{
		UIGMovesetComponent* ms = ((AIGCharacter*)ch)->Moveset;
		if (!ms) return false;
		if ((UObject*)ms->SpecialOneRepData.Move != m1 || (int)ms->SpecialOneRepData.Tier != t1)
		{ ms->SpecialOneRepData.Move = (UIGMoveMontage*)m1; ms->SpecialOneRepData.Tier = (EMoveTier)t1; SpecCall(ms, rep1); }
		if ((UObject*)ms->SpecialTwoRepData.Move != m2 || (int)ms->SpecialTwoRepData.Tier != t2)
		{ ms->SpecialTwoRepData.Move = (UIGMoveMontage*)m2; ms->SpecialTwoRepData.Tier = (EMoveTier)t2; SpecCall(ms, rep2); }
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
struct SpecStat { float v, b; int n; uint8_t t[8]; float sv[8], se[8]; };
static int WriteBorrowedStatsLeaf(AActor* ch, const SpecStat* st, int n, UFunction* rep)   // 1 changed, 0 same, -1 failed
{
	__try
	{
		UIGActorModValueManager* m = ((AIGCharacter*)ch)->ModValueManager;
		if (!m || !SpecGrowArray(&m->ModifiedCharacterStats, n, sizeof(FIGModValueFloat))) return -1;
		bool changed = false;
		for (int i = 0; i < n; i++)
		{
			uint8_t* e = (uint8_t*)&m->ModifiedCharacterStats[i];
			float* v = (float*)e;
			if (v[0] != st[i].v || v[1] != st[i].b) { v[0] = st[i].v; v[1] = st[i].b; changed = true; }
			struct Raw { uint8_t* data; int32_t count, max; };
			Raw* a = (Raw*)(e + 8);
			bool same = a->count == st[i].n;
			for (int k = 0; same && k < st[i].n; k++)
				same = a->data[k * 12] == st[i].t[k] && *(float*)(a->data + k * 12 + 4) == st[i].sv[k];
			if (same) continue;
			if (a->count < st[i].n && !SpecGrowArray(a, st[i].n, 12)) return -1;
			a->count = st[i].n;
			for (int k = 0; k < st[i].n; k++)
			{
				uint8_t* q = a->data + k * 12;
				q[0] = st[i].t[k]; *(float*)(q + 4) = st[i].sv[k]; *(float*)(q + 8) = st[i].se[k];
			}
			changed = true;
		}
		if (changed) SpecCall(m, rep);
		return changed ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static std::vector<std::string> SpecSplit(const std::string& s, char sep)
{
	std::vector<std::string> out;
	size_t a = 0;
	for (;;)
	{
		const size_t b = s.find(sep, a);
		out.push_back(s.substr(a, b == std::string::npos ? std::string::npos : b - a));
		if (b == std::string::npos) break;
		a = b + 1;
	}
	return out;
}
static void ApplyBorrowedLine(const std::string& line)
{
	if (!g_SpecBorrowed) return;
	if (line.rfind("RVSPEC|R|", 0) == 0)
	{
		const auto f = SpecSplit(line, '|');
		if (f.size() >= 4) { g_SpecRotPitch = (float)atof(f[2].c_str()); g_SpecRotYaw = (float)atof(f[3].c_str()); g_SpecRotHave = true; }
		return;
	}
	if (line.rfind("RVSPEC|M|", 0) == 0)
	{
		std::vector<SpecStat> st;
		for (const std::string& e : SpecSplit(line.substr(9), ';'))
		{
			const auto p = SpecSplit(e, ',');
			if (p.size() < 3 || st.size() >= 32) continue;
			SpecStat x{};
			x.v = (float)atof(p[0].c_str()); x.b = (float)atof(p[1].c_str());
			for (size_t k = 3; k < p.size() && x.n < 8; k++)
			{
				const auto q = SpecSplit(p[k], ':');
				if (q.size() < 3) continue;
				x.t[x.n] = (uint8_t)atoi(q[0].c_str()); x.sv[x.n] = (float)atof(q[1].c_str()); x.se[x.n] = (float)atof(q[2].c_str()); x.n++;
			}
			st.push_back(x);
		}
		if (!st.empty())
		{
			if (WriteBorrowedStatsLeaf(g_SpecBorrowed, st.data(), (int)st.size(), SpecFunctions().statsRep) > 0) g_SpecPodsPending = true;
		}
		return;
	}
	if (line.rfind("RVSPEC|H|", 0) != 0) return;
	const auto f = SpecSplit(line, '|');
	if (f.size() >= 28)
	{
		const float pods[3] = { (float)atof(f[25].c_str()), (float)atof(f[26].c_str()), (float)atof(f[27].c_str()) };
		for (int i = 0; i < 3; i++) if (pods[i] != g_SpecPods[i]) { g_SpecPods[i] = pods[i]; g_SpecPodsPending = true; }
	}
	// slots 1..4: class f[15+2i], dur f[16+2i]; specials f[28..31]; types/params f[44..51]; hand f[52..55]
	if (f.size() < 56) return;
	SpecInvItem items[5] = {};
	items[0] = { (UClass*)SpecFindByName(f[52]), atoi(f[53].c_str()), atoi(f[54].c_str()), atoi(f[55].c_str()) };
	for (int i = 0; i < 4; i++)
		items[i + 1] = { (UClass*)SpecFindByName(f[15 + i * 2]), atoi(f[16 + i * 2].c_str()), atoi(f[44 + i * 2].c_str()), atoi(f[45 + i * 2].c_str()) };
	for (auto& it : items) if (!it.cls) it = {};
	const SpecFns& fns = SpecFunctions();
	const int changed = WriteBorrowedInventoryLeaf(g_SpecBorrowed, items, fns.invRep, fns.slotEvent, fns.invUpdated);
	if (changed > 0) { g_SpecInvPending = true; RefreshInventoryWidgets(); }
	UObject* m1 = SpecFindByName(f[28]); UObject* m2 = SpecFindByName(f[30]);
	WriteBorrowedMovesLeaf(g_SpecBorrowed, m1, m1 ? (std::max)(0, atoi(f[29].c_str()) - 1) : 0, m2, m2 ? (std::max)(0, atoi(f[31].c_str()) - 1) : 0,
		SpecFunctions().one, SpecFunctions().two);
}
// ClientMessage's FString (at 0) as ASCII, up to 1500 chars - only "RVSPEC|" lines are used.
static std::string ReadSpecLine(uint8_t* parms)
{
	auto* fs = reinterpret_cast<FString*>(parms);
	if (!fs->Data() || fs->Count() <= 7) return "";
	const wchar_t* w = fs->Data();
	if (w[0] != L'R' || w[1] != L'V' || w[2] != L'S') return "";
	std::string out;
	for (int i = 0; i < fs->Count() - 1 && i < 1500; ++i)
		out += (w[i] >= 32 && w[i] < 127) ? static_cast<char>(w[i]) : '?';
	return out;
}
// ---- ProcessEvent fast path (performance) -------------------------------------------------------------
// The game fires thousands of ProcessEvent calls per frame (UI, animation, abilities). PatchProcessEvent used to
// turn every one's function AND class name into a std::string and run dozens of name tests on them - real CPU
// time every frame (low FPS / stutters on weaker PCs, player report 2026-10-15). Almost none of those events are
// ones we act on. So each UFunction is classified ONCE (does its name contain anything the hook below reacts to?)
// and each UClass once (the one class-keyed rule: the Playground teammate badge), and the answer is kept in a
// small lock-free table keyed by the pointer. Unwatched events go straight to the game.
// Diagnostics (-RVNativeDiagnostics / RVPATCH_DIAG) and moderator spectate (g_SpecBorrowed) always take the full
// path, so their tracing and Server* filtering see everything.
static const char* const kPeWatchedNames[] = {
	// exact names / prefixes the hook acts on
	"CancelMatchmaking", "ClientMessage", "ClientReturnToMainMenu", "ClientTravel", "ClientWasKicked",
	"ConsumeAllInputEvents", "StopConsumptionOfAllInputEvents", "DoLogoutError", "ExecuteConsoleCommand",
	"HandleNetworkError", "HandleTravelError", "InvitePlayer", "KickPlayer", "JoinFoundMatchmakingServer",
	"OnEnteredFrontendHandleSyncOfflinePurchasesError", "OnErrorDuringSyncWithOfflinePurchases", "OnGainFocus",
	"OnGameFlowStateChanged", "OnLegendShown", "OnMatchmakingCancelled", "OnMatchmakingPressed", "OnRoundFinished_cb",
	"OnPartyPlayerJoined", "ReceiveBeginPlay", "RespawnCharacter", "ServerRequestRespawn", "ShowPopup", "ShowScreen",
	"UpdatePlayerAttributeData", "PlaySelected", "PlayButtonSelected", "MatchmakingError", "MatchmakingFound",
	// Restricted Matches UI gates we answer (see the Social_Settings block in PatchProcessEvent)
	"IsCrossplayEnabled", "ShouldDisableRestrictedMatchCreateandJoinButtons", "ShouldDisableCopyInviteCodeButton",
	"PartyMatchmaking", "EventHandleOnPartyMatchmakingError", "OnPartyMatchmakingError",
	// debug / cheat commands (IsDebugConsoleCommand)
	"RequestSpawnBot", "RequestLevelRestart", "RequestDestroyBot", "RequestTriggerNearestEvent", "RequestSkipWaitForPlayers",
	"RequestChangeOnlyUseDemoRingsFlag", "TriggerAISpawnersOfTag", "RescueMe", "DownTeammate", "SetDebugMoveTier",
	"SetInfiniteHealth", "SetInfiniteStamina", "SetAllToFollowMe", "StopAllScriptedPlayers",
	// the party / matchmaking / popup log ("interesting" below) - logged, so kept
	"Teammate", "Party", "Matchmak", "MatchConfig", "Solo", "Group", "Eligib", "CanStart", "Error", "Popup", "Play",
	"Queue", "Valid", "Try", "Join", "Leave", "Show", "Modal", "Start",
};

static bool PeClassifyFunction(const void* key)
{
	UFunction* fn = (UFunction*)key;
	const std::string n = fn->GetName();
	if (n.rfind("Exec", 0) == 0 || n.rfind("Debug", 0) == 0) return true;   // debug console commands
	for (const char* w : kPeWatchedNames)
		if (n.find(w) != std::string::npos) return true;
	// Engine cheat manager functions (God, Fly, Teleport...) - declared on a *CheatManager class.
	if (UObject* outer = fn->Outer)
		if (std::string(outer->GetName()).find("CheatManager") != std::string::npos) return true;
	return false;
}

static bool PeClassifyClass(const void* key)
{
	return ShouldCollapseSoloPartyBadge(((UClass*)key)->GetName());
}

// Lock-free direct-mapped cache: slot = key | answer (UObjects are 8-byte aligned, so bit 0 is free). A
// collision just recomputes; a torn read can't happen (one 64-bit atomic per slot).
static bool PeCached(std::atomic<uintptr_t>* table, size_t size, const void* key, bool (*classify)(const void*))
{
	const uintptr_t k = reinterpret_cast<uintptr_t>(key);
	std::atomic<uintptr_t>& slot = table[((k >> 4) ^ (k >> 17)) & (size - 1)];
	const uintptr_t v = slot.load(std::memory_order_relaxed);
	if ((v & ~uintptr_t(1)) == k) return (v & 1) != 0;
	const bool watched = classify(key);
	slot.store(k | (watched ? 1 : 0), std::memory_order_relaxed);
	return watched;
}
static std::atomic<uintptr_t> s_PeFnCache[16384];
static std::atomic<uintptr_t> s_PeClassCache[4096];
// Map change: blueprint classes / functions of the old world can be unloaded and their memory reused by new
// ones - forget every answer so a reused address is classified again.
static void PeCacheReset()
{
	for (auto& s : s_PeFnCache) s.store(0, std::memory_order_relaxed);
	for (auto& s : s_PeClassCache) s.store(0, std::memory_order_relaxed);
}

// True = this event can go straight to the game (nothing in PatchProcessEvent reacts to it).
static bool PeFastPathOk(UObject* obj, UFunction* fn)
{
	if (!fn || g_SpecBorrowed || NativeDiagnosticsEnabled()) return false;
	if (PeCached(s_PeFnCache, 16384, fn, PeClassifyFunction)) return false;
	if (obj && obj->Class && PeCached(s_PeClassCache, 4096, obj->Class, PeClassifyClass)) return false;
	return true;
}

// Server lines that came while a world was loading (the quiet window): held until it is over. The ring
// timer ("RVSPEC|G") is not kept - it counts down from when it arrives, and the server sends it again.
static UFunction* g_ClientMessageFn = nullptr;
static std::vector<std::string> g_QuietLines;
static void KeepQuietLine(void* parms)
{
	if (g_QuietLines.size() >= 16) return;
	const std::string line = ReadSpecLine(reinterpret_cast<uint8_t*>(parms));
	if (line.rfind("RVSPEC|P|", 0) == 0 || line.rfind("RVSPEC|D|", 0) == 0 || line.rfind("RVSPEC|W|", 0) == 0)
		g_QuietLines.push_back(line);
}
static void HandleQuietLines()
{
	std::vector<std::string> lines;
	lines.swap(g_QuietLines);
	for (const std::string& line : lines)
	{
		if (line.rfind("RVSPEC|D|", 0) == 0) StatsOverlay::PinHolidayDecorations();
		else if (line.rfind("RVSPEC|W|", 0) == 0) Weather::SetZones(line);
		else if (line.rfind("RVSPEC|P|", 0) == 0) TakeoverFloor::OnLine(line, nullptr);   // answered from the HUD tick
	}
	if (!lines.empty()) Say("QUIET handled " + std::to_string(lines.size()) + " server line(s) kept while the world was loading");
}

static void __fastcall PatchProcessEvent(UObject* obj, UFunction* fn, void* parms)
{
	// A world travel is in flight: hand every call straight to the engine and look at none of it.
	// This hook runs on EVERY UObject call - thousands of them while a world is being torn down, on
	// objects that are already half gone - and Hook.h names exactly this case: "any code outside the
	// per-tick dispatcher that touches live game objects should check this first". Leaving a replay
	// crashed about a second into the travel until this was here.
	if (GetTickCount64() < g_TickQuietUntil)
	{
		// ...except the server's own lines to us. A player who joins a running match is taken over into
		// a bot while their game is still loading the map (the quiet window runs 12-20 s after the
		// travel), and every line the server sent then was lost: no floor answer, no holiday sections
		// (live a live server 2026-11-04). They are kept and handled once the quiet window is over. Only the
		// pointer is compared here, and the line is copied out of the call's own parameters.
		if (fn && parms && fn == g_ClientMessageFn) KeepQuietLine(parms);
		ForwardEngineProcessEvent(obj, fn, parms);
		return;
	}
	if (!g_ClientMessageFn)
	{
		static bool s_Looked = false;   // once, outside any quiet window
		if (!s_Looked) { s_Looked = true; g_ClientMessageFn = UObject::FindObject<UFunction>("Function Engine.PlayerController.ClientMessage"); }
	}
	if (!g_QuietLines.empty()) HandleQuietLines();
	// The Servers tab owns the keyboard while its page is open. It has to see
	// every event before the fast path, because none of the keys it handles
	// are in the watched-name list below.
#if RVCLIENT_WITH_CONTRIB_MODULES
	if (!t_RVOwnCall && CommunityTab::OnProcessEvent(obj, fn, parms))
		return;
	if (!t_RVOwnCall)
		FrontendTabFix::OnProcessEvent(obj, fn, parms);
#endif
	if (PeFastPathOk(obj, fn))
	{
		void* faultAt = nullptr;
		DWORD faultCode = 0;
		const int Faulted = ForwardCaptureFault(obj, fn, parms, &faultAt, &faultCode);
		if (Faulted)
		{
			static ULONGLONG s_FastGuardLog = 0;
			const ULONGLONG now = GetTickCount64();
			if (now >= s_FastGuardLog)
			{
				s_FastGuardLog = now + 1000;
				char code[16];
				sprintf_s(code, "%08lX", faultCode);
				Say("PE forward faulted (guarded) - " + std::string(fn->GetName()) + " skipped - at " +
					(faultAt ? DescribeCodeAddress(faultAt) : std::string("?")) + " code " + code);
			}
		}
#if RVCLIENT_WITH_CONTRIB_MODULES
		else if (!t_RVOwnCall)
			StatsOverlay::OnPostProcessEvent(obj, fn, parms);
#endif
		if (!Faulted && !t_RVOwnCall) PgQueue::OnPost(obj, fn);
		return;
	}
	std::string fname, cname;
	if (fn)
	{
		fname = fn->GetName();
		if (fname == "ClientTravel" || fname == "ClientTravelInternal" || fname == "ReceiveBeginPlay" && obj && obj->Class &&
			std::string(obj->Class->GetName()).find("GameState") != std::string::npos)
			PeCacheReset();   // new world coming / started (see PeCacheReset)
		if (!t_RVOwnCall && IsDebugConsoleCommand(fname, obj))
		{
			static std::unordered_map<std::string, ULONGLONG> s_LastSent;
			const ULONGLONG now = GetTickCount64();
			ULONGLONG& last = s_LastSent[fname];
			if (!last || now - last >= 3000)
			{
				last = now;
				Bridge::Send("DEBUGCMD|" + fname);
				RVLog::Line("DEBUGCMD", fname + " (console) - reported");
			}
		}
		// A knockout while a replay is playing: the game's own HUD event, which names the player who
		// did it as well as the one who went down. It is the only place a replay can learn that -
		// the character itself only knows that it is out. Remembered for a few seconds and matched
		// to the state change in the telemetry tick, so the feed reads "Alice knocked out Bob".
		if (parms && ReplayActiveLeaf() &&
			(fname == "HandleOnKnockOutOccured" || fname == "HandleOnKnockoutOccurred"
			 || fname == "HandleOnKnockoutOccurredPotentiallyAwardFans"))
		{
			char vic[80] = { 0 }, att[80] = { 0 };
			ReplayKnockoutNamesLeaf(parms, vic, att);
			if (vic[0])
			{
				const ULONGLONG koNow = GetTickCount64();
				AcquireSRWLockExclusive(&g_ReplayKoLock);
				g_ReplayLastAttacker[vic] = { att[0] ? std::string(att) : std::string(), koNow };
				ReleaseSRWLockExclusive(&g_ReplayKoLock);
			}
			return;   // nothing of the game's own HUD runs in a replay anyway
		}
		// Leaving a replay through the GAME's own menu - Escape is the game's own key and opens
		// whatever it normally opens; whatever they press there to leave ends up calling one of
		// these. In a live match the game would disconnect; a replay has no server to disconnect
		// from, so we take the call, leave our own way (ReplayLeave: the launcher restarts the game)
		// and do not pass it on.
		if (ReplayActiveLeaf() && !g_ReplayLeaving &&
			(fname == "LeaveMatch" || fname == "QuitMatch" || fname == "ReturnToMainMenu"
			 || fname == "ReturnToMainMenuHost" || fname == "ClientReturnToMainMenu"
			 || fname == "ClientReturnToMainMenuWithTextReason" || fname == "ExitToMainMenu"))
		{
			// Parked, not done here: this is the widget's own call stack, and tearing the world down
			// underneath it is exactly the sort of thing that crashes a frame later. The tick picks
			// it up (ReplayPlaybackTick).
			RVLog::Line("REPLAY", ("leaving from the game's own menu (" + fname + ")").c_str());
			g_ReplayLeaveWanted = true;
			return;
		}
		if (g_SpecBorrowed && obj && fname.size() > 6 && fname.compare(0, 6, "Server") == 0 &&
		    (obj == (UObject*)g_SpecBorrowed || obj->Outer == (UObject*)g_SpecBorrowed))
		{
			return;
		}
		// Moderator spectate: the server sends the watched player's HUD as ClientMessage "RVSPEC|..." lines
		// (FString S at 0). Drawn by SpectatorHud, kept out of the console.
		if (parms && fname == "ClientMessage")
		{
			g_ClientMessageFn = fn;   // for the quiet window above
			const std::string line = ReadSpecLine(reinterpret_cast<uint8_t*>(parms));
			// The server has the holiday decorations on (Server.dll HolidayDecorSweep): load the HQ4 sections.
			if (line.rfind("RVSPEC|D|", 0) == 0) { StatsOverlay::PinHolidayDecorations(); return; }
			if (line.rfind("RVSPEC|W|", 0) == 0) { Weather::SetZones(line); return; }
			// A lightning strike (Server.dll StormSweep). Not kept through the loading window: a late one is skipped.
			if (line.rfind("RVSPEC|L|", 0) == 0) { WorldStorm::OnLine(line); return; }
			// After a bot takeover: where the ring is, for the timer at the top (Server.dll TakeoverRingTell).
			if (line.rfind("RVSPEC|G|", 0) == 0) { RingHud::OnLine(line); return; }
			// A bot takeover: is the floor under the bot here in our game yet (Server.dll PossProbe)?
			if (line.rfind("RVSPEC|P|", 0) == 0) { TakeoverFloor::OnLine(line, reinterpret_cast<APlayerController*>(obj)); return; }
			if (line.rfind("RVSPEC|", 0) == 0) { ApplyBorrowedLine(line); SpectatorHud::OnLine(line); return; }
		}
		// Kicked by the server (moderator, ban, timeout, outfit check...): the game's own popup comes up
		// empty, so show the reason in our notice box. Params: FText Reason / KickReason at 0.
		if (parms && (fname == "ClientWasKicked" || fname == "ClientReturnToMainMenuWithTextReason"))
		{
			wchar_t reason[600];
			if (TryReadFText(parms, reason, 600) && reason[0]) Notice::ShowReason(reason);
		}
		// Party leader actions (players couldn't kick - or invite - from the in-game party):
		// log every kick / invite the game attempts and the network client's answer (sent, or
		// refused + why), and send a kick through the launcher too - its backend link works.
		if (parms && (fname == "KickPlayerFromParty" || fname == "TestKickPlayerFromParty" ||
		              fname == "KickPlayer" || fname == "InvitePlayer"))
		{
			const std::string cls = (obj && obj->Class) ? std::string(obj->Class->GetName()) : std::string();
			const std::string id = ReadEngineFString(reinterpret_cast<uint8_t*>(parms), 0);
			if (fname == "KickPlayerFromParty" || fname == "TestKickPlayerFromParty")
			{
				Bridge::Send("PARTYKICK|" + id);
				Say("PARTY kick requested in game for '" + id + "' (" + cls + ") - also sent via the launcher");
			}
			if (g_OrigProcessEvent) g_OrigProcessEvent(obj, fn, parms);
			if (cls.find("CozmoClientParty") != std::string::npos)
			{
				// UIGCozmoClientParty_KickPlayer/InvitePlayer_Params: ErrorString@0x20, ReturnValue@0x30.
				const bool sent = reinterpret_cast<uint8_t*>(parms)[0x30] != 0;
				const std::string err = ReadEngineFString(reinterpret_cast<uint8_t*>(parms), 0x20);
				RVLog::Line(sent ? "PARTY" : "PARTY-ERROR", fname + " '" + id + "' -> " +
					(sent ? std::string("sent") : "failed: " + (err.empty() ? std::string("(no reason)") : err)));
			}
			return;
		}
		// Track the IGUI input-grabbing lifecycle so a stuck modal layer can be
		// cleared from the tick pump (see KillStuckPopupInputConsumption).
		if (fname == "ConsumeAllInputEvents")
		{
			s_InputConsumeTick = GetTickCount64();
			cname = (obj && obj->Class) ? std::string(obj->Class->GetName()) : std::string();
			s_InputConsumer = cname + "::" +
				(obj ? std::string(obj->GetName()) : std::string());
		}
		else if (fname == "StopConsumptionOfAllInputEvents")
		{
			s_InputStopTick = GetTickCount64();
			s_InputConsumer.clear();
		}
		if (parms && fname == "DoLogoutError")
		{
			struct ErrParams { uint8_t bValid, Source, System, Pad; int32_t CallCode, ErrorCode; };
			auto* e = reinterpret_cast<ErrParams*>(parms);
			if (e->System == 2 && e->CallCode == 1 && e->ErrorCode == 2)
			{
				static ULONGLONG s_Log = 0;
				const ULONGLONG now = GetTickCount64();
				if (now >= s_Log)
				{
					s_Log = now + 30000;
					Say("DoLogoutError PD-012 swallowed - staying in frontend");
				}
				return;
			}
			// Non-PD-012 logout errors still reach the game, but log the params
			// once each so a future kick isn't invisible in the trace.
			{
				static std::unordered_set<uint32_t> s_Logged;
				const uint32_t key = ((uint32_t)e->System << 16) |
					((uint32_t)e->CallCode << 8) | (uint32_t)e->ErrorCode;
				if (s_Logged.insert(key).second)
				{
					if (cname.empty() && obj && obj->Class)
						cname = obj->Class->GetName();
					Say("DoLogoutError PASSED THROUGH sys=" + std::to_string(e->System) +
						" call=" + std::to_string(e->CallCode) +
						" err=" + std::to_string(e->ErrorCode) + " on " + cname);
				}
			}
		}

		// Quit-match frontend kick: FSheikTask_SyncOfflinePurchases runs on every
		// frontend entry and fails at GetPlatformAuthToken (no EOS login on this
		// build - SheikError src=2 sys=5, then the task broadcasts
		// OnErrorDuringSyncWithOfflinePurchases with src=1 sys=4 err=-1). The BP
		// handlers show 'Updating Items Failed', leave the party and kick
		// FrontendToEntry, where 'Unable to Read Game Data' (TS-11-1) replaces
		// the lobby. Suppress both handlers so quit-match returns to the lobby
		// like retail. Store cosmetics still work - this only drops the error
		// notification, not the store system's data.
		if (fname == "OnEnteredFrontendHandleSyncOfflinePurchasesError" ||
			fname == "OnErrorDuringSyncWithOfflinePurchases")
		{
			static ULONGLONG s_SyncLog = 0;
			const ULONGLONG now = GetTickCount64();
			if (now >= s_SyncLog)
			{
				s_SyncLog = now + 30000;
				if (cname.empty() && obj && obj->Class)
					cname = obj->Class->GetName();
				Say("SyncOfflinePurchases error swallowed (" + cname + "::" + fname +
					") - staying in frontend");
			}
			return;
		}

		// GN-00-1 / solo-party diagnostic: once per unique Class::Function for
		// party/teammate/matchmaking-flavored calls, so a live repro shows the
		// exact native function that drives party state or raises the popup.
		cname = (obj && obj->Class) ? obj->Class->GetName() : std::string();

		// Quit-match return: a live match world has a GameState the frontend
		// map never does (TEAMSTATE logs 'no GameState' in lobby), so the tick
		// latches s_SawMatchWorld during play. A SheikFrontend_C BeginPlay that
		// arrives after having seen one is a return-from-match - the
		// first-ever load has none. The party itself PERSISTS (players keep
		// their squad until they explicitly Leave Party); we only re-drive the
		// lobby actors so remote members' characters respawn on the beach.
		if (fname == "ReceiveBeginPlay" &&
			cname.find("SheikFrontend") != std::string::npos && s_SawMatchWorld)
		{
			s_SawMatchWorld = false;
			s_LobbyActorsAt = GetTickCount64() + 1500; // let the frontend settle
		}

		// False-party HUD: a wrongly-partied solo client draws
		// WBP_Sheik_TeammateInfo_Playground (top-left name badge) plus the
		// TeammateInfo containers. Collapse them every time they touch
		// ProcessEvent - the game re-shows them on events, so a one-shot
		// Construct collapse is not enough. WBP_ prefix keeps this to UMG
		// widgets (BTD_/SheikRes* Teammate classes are not UWidgets).
		static bool s_InTeammateCollapse = false;
		if (!s_InTeammateCollapse && obj &&
			ShouldCollapseSoloPartyBadge(cname) &&
			reinterpret_cast<const uint8_t*>(obj)[0xC3] != 1) // UWidget::Visibility != Collapsed
		{
			static UFunction* s_SetVisFn = nullptr;
			if (!s_SetVisFn)
				s_SetVisFn = UObject::FindObject<UFunction>(
					"Function UMG.Widget.SetVisibility");
			if (s_SetVisFn)
			{
				s_InTeammateCollapse = true;
				struct { uint8_t InVisibility; } p{ 1 }; // Collapsed
				GuardedProcessEvent(obj, s_SetVisFn, &p);
				s_InTeammateCollapse = false;
			}
		}

		// Identity isolation: without an EOS persona the game resolves the
		// local PlayerName from the machine name, so two same-PC instances
		// publish identical party attributes. Rewrite the outgoing name with
		// our resolved guest name (SEH leaf keeps __try out of this function).
		if (parms && fname == "UpdatePlayerAttributeData" &&
			cname.compare(0, 16, "SheikPartyManage") == 0 &&
			RewritePlayerNameLeaf(parms))
		{
			Say("PlayerName rewritten -> " +
				std::string(ResolvedGuestName().begin(), ResolvedGuestName().end()));
		}


		// Roster-corruption fix: backfill the FM account record for a newly
		// joined party member the moment the engine announces them, using the
		// real CozmoId from the delegate's own params (see
		// BackfillJoinedMemberLeaf) rather than the corrupted
		// GetPartyMemberNames() list or an unresolved native struct.
		if (parms && cname.compare(0, 16, "SheikPartyManage") == 0 &&
			(fname == "OnPartyPlayerJoined" || fname == "OnPartyPlayerJoined__DelegateSignature"))
		{
			wchar_t idbuf[96] = {};
			if (BackfillJoinedMemberLeaf(obj, parms, idbuf, 96))
			{
				std::string narrow;
				for (wchar_t* p = idbuf; *p; ++p) narrow += (*p < 128) ? (char)*p : '?';
				Say("FM account populated for party member (join event): '" + narrow + "'");
			}
		}
		// Voice room scoping: every server connect runs through
		// ExecuteConsoleCommand("open <ip:port>"). Latch the address into
		// VoiceBridge so the ODIN room id is per-server - without this the
		// global ODIN gateway would leak voice between different servers.
		// Bare map names ("Frontend"/"CollectibleWorld") carry no ':' or '.'
		// and normalize to "" inside SetGameServer, so they pass harmlessly.
		if (parms && fname == "ExecuteConsoleCommand")
		{
			static UFunction* s_ExecConsoleCmdFn = nullptr;
			if (!s_ExecConsoleCmdFn)
				s_ExecConsoleCmdFn = UObject::FindObject<UFunction>(
					"Function Engine.KismetSystemLibrary.ExecuteConsoleCommand");
			if (fn == s_ExecConsoleCmdFn)
			{
				auto* cp = (UKismetSystemLibrary_ExecuteConsoleCommand_Params*)parms;
				std::string cmd = cp->Command.IsValid() ? cp->Command.ToString() : std::string();
				std::string cmdLower = cmd;
				for (char& c : cmdLower) c = (char)tolower((unsigned char)c);
				size_t op = cmdLower.find("open ");
				if (op != std::string::npos)
				{
					std::string target = cmd.substr(op + 5);
					size_t a = target.find_first_not_of(" \t\r\n\"");
					size_t b = target.find_last_not_of(" \t\r\n\"");
					if (a != std::string::npos)
					{
						target = target.substr(a, b - a + 1);
						if (target.find(':') != std::string::npos ||
							target.find('.') != std::string::npos)
						{
							Say("connect detected: 'open " + target +
								"' - binding voice room to this server");
							VoiceBridge::SetGameServer(target);
						}
					}
				}
			}
		}

		const bool interesting =
			fname.find("Teammate") != std::string::npos ||
			cname.find("TeammateInfo") != std::string::npos ||
			fname.find("Party") != std::string::npos ||
			fname.find("Matchmak") != std::string::npos ||
			fname.find("MatchConfig") != std::string::npos ||
			fname.find("Solo") != std::string::npos ||
			fname.find("Group") != std::string::npos ||
			fname.find("Eligib") != std::string::npos ||
			fname.find("CanStart") != std::string::npos ||
			fname.find("Error") != std::string::npos ||
			fname.find("Popup") != std::string::npos ||
			fname.find("Play") != std::string::npos ||
			fname.find("Queue") != std::string::npos ||
			fname.find("Valid") != std::string::npos ||
			fname.find("Try") != std::string::npos ||
			fname.find("Join") != std::string::npos ||
			fname.find("Leave") != std::string::npos ||
			fname.find("Show") != std::string::npos ||
			fname.find("Modal") != std::string::npos ||
			fname.find("Start") != std::string::npos ||
			cname.find("Popup") != std::string::npos ||
			cname.find("Error") != std::string::npos;
		// Trace-all window: PlaySelected/ShowPopup open a short window where
		// EVERY ProcessEvent is logged - catches the native UFunction the BP
		// consults that our keyword filter cannot name.
		static ULONGLONG s_TraceUntil = 0;
		if (fname == "PlaySelected" || fname == "PlayButtonSelected")
			RVLog::Line("PLAY", "Native Play action: " + cname + "::" + fname);
		if (NativeDiagnosticsEnabled() && (fname == "PlaySelected" || fname == "ShowPopup"))
			s_TraceUntil = GetTickCount64() + 3000;
		// Game-modes screen: spinner means the card-populate path never ran.
		// Dump the class function map + trace everything for 5s when it shows
		// so we can see which gate (configs-ready delegate, leader check,
		// filtered list) blocks the tiles.
		if (NativeDiagnosticsEnabled() && cname.find("GameModesScreen") != std::string::npos &&
		    (fname == "ShowScreen" || fname.find("ExecuteUbergraph") == 0))
		{
			s_TraceUntil = GetTickCount64() + 5000;
			DumpFunctionScript(fn);
			for (UFunction* f : UObject::FindObjects<UFunction>())
			{
				if (!f) continue;
				const std::string full = f->GetFullName();
				if (full.find("WBP_Sheik_GameModesScreen_C.") != std::string::npos)
					DumpFunctionScript(f);
			}
		}
		// Bytecode dump: the PlaySelected graph's natives hide behind
		// EX_CallMath. Resolve every UFunction* in the script to a name.
		if (NativeDiagnosticsEnabled() && cname.find("PlayButton") != std::string::npos &&
		    (fname.find("Selected") != std::string::npos ||
		     fname.find("ExecuteUbergraph") == 0 ||
		     fname.find("OnSuccess_") == 0 || fname.find("OnFailure_") == 0 ||
		     fname.find("OnCancelled") == 0))
		{
			DumpFunctionScript(fn);
			// Dump EVERY function on the play-button class: the ubergraph's
			// validation region past +0xc67 uses FName-encoded local calls, so
			// the full function map is what reveals the check names.
			for (UFunction* f : UObject::FindObjects<UFunction>())
			{
				if (!f) continue;
				const std::string full = f->GetFullName();
				if (full.find("WBP_Sheik_PlayButton_C.") != std::string::npos)
					DumpFunctionScript(f);
			}
		}
		const bool tracing = GetTickCount64() < s_TraceUntil;
		if (tracing && fname != "OnMouseMove" && fname != "OnMouseEnter" &&
		    fname != "OnMouseLeave" && fname != "Tick")
			Say("TRACE " + cname + "::" + fname);
		// GN-00-1 param capture: ShowPopup carries FPopupQueueData whose
		// PopupData has Header/Body/ErrorCode FTexts at 0x18/0x30/0x48.
		if (parms && fname == "ShowPopup" && cname.find("PopupSystem") != std::string::npos)
		{
			const char* p = reinterpret_cast<const char*>(parms);
			wchar_t h[256], b[512], e[256];
			TryReadFText(p + 0x18, h, 256);
			TryReadFText(p + 0x30, b, 512);
			TryReadFText(p + 0x48, e, 256);
			const std::string errCode = NarrowBuf(e);
			Say("POPUP type=" + std::to_string((int)(uint8_t)p[6]) +
			    " prio=" + std::to_string((int)(uint8_t)p[5]) +
			    " header='" + NarrowBuf(h) + "' body='" + NarrowBuf(b) +
			    "' err='" + errCode + "'");
			if (errCode == "GN-00-1")
			{
				RVLog::Line("PLAY", "GN-00-1 validation failed; preserving native error");
				DumpPartyState("Play-validation-failed");
				// Who raised it? The Restricted Matches buttons refuse with GN-00-1 and an EMPTY
				// header/body, and no Blueprint gate shows up in the widget trace - so capture the
				// native return addresses here and resolve them in the disassembler. Logged as
				// exe-relative RVAs so they line up with the static analysis of the shipping exe.
				void* frames[16] = {};
				const USHORT n = RtlCaptureStackBackTrace(1, 16, frames, nullptr);
				const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
				std::string trace;
				char buf[32];
				for (USHORT i = 0; i < n; ++i)
				{
					const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
					if (a > base && a - base < 0x6000000)
					{
						sprintf_s(buf, "exe+0x%llX ", (unsigned long long)(a - base));
						trace += buf;
					}
				}
				Say("GN00PROBE callers: " + (trace.empty() ? std::string("none in exe") : trace));
				// Name the Blueprint graph that raised it: local script calls never
				// reach ProcessEvent, but their FFrame is still on the stack.
				void* nodes[8] = {};
				void* objs[8] = {};
				void* fnCls = UObject::FindObject<UClass>("Class CoreUObject.Function");
				const int nb = ScanBpStackLeaf(fnCls, nodes, objs, 8);
				std::string bp;
				for (int i = 0; i < nb; ++i)
				{
					bp += " | " + static_cast<UObject*>(nodes[i])->GetFullName() +
					      " on " + static_cast<UObject*>(objs[i])->GetName();
				}
				Say("GN00PROBE bp stack:" + (bp.empty() ? std::string(" none found") : bp));
				// The popup FText strings resolve through a localized string table,
				// so NarrowBuf turns them into '?'. Dump the raw UTF-16 instead.
				for (int which = 0; which < 2; ++which)
				{
					const wchar_t* s = which == 0 ? h : b;
					std::string u16;
					char ub[8];
					int k = 0;
					for (; k < 96 && s[k]; ++k)
					{
						snprintf(ub, sizeof(ub), "%04x ", (unsigned)(uint16_t)s[k]);
						u16 += ub;
					}
					Say(std::string("GN00PROBE ") + (which == 0 ? "header" : "body") +
					    " utf16(" + std::to_string(k) + "): " + u16);
				}
			}
		}
		// Latent BP callbacks (OnSuccess_<guid>/OnFailure_<guid>) on the play
		// button carry the async result - hex dump + FText scan shows what
		// the graph inspected before deciding to raise the popup.
		if (NativeDiagnosticsEnabled() && parms && cname.find("PlayButton") != std::string::npos &&
		    (fname.find("OnSuccess_") == 0 || fname.find("OnFailure_") == 0))
		{
			const uint16_t psz = fn->ParmsSize;
			const int len = psz > 0x80 ? 0x80 : (int)psz;
			const unsigned char* p = reinterpret_cast<const unsigned char*>(parms);
			std::string hex;
			for (int i = 0; i < len; ++i)
			{
				char buf[4];
				snprintf(buf, sizeof(buf), "%02x", p[i]);
				hex += buf;
				if ((i & 7) == 7) hex += ' ';
			}
			Say("LATENT " + fname + " parms[" + std::to_string(len) + "]: " + hex);
			for (int off = 0; off + 0x18 <= len; off += 8)
			{
				wchar_t t[256];
				if (TryReadFText(p + off, t, 256) && t[0])
					Say("LATENT " + fname + " ftext@+0x" +
					    std::to_string(off) + "='" + NarrowBuf(t) + "'");
			}
		}
		if (interesting)
		{
			// Error/popup-ish names log EVERY call - a repeated fire at button
			// press time is the signal we are tracing, not just existence.
			// Hover/animation/tick callbacks fire many times a second on any popup
			// widget - log those once like everything else, never every call.
			const bool noise =
				fname.find("OnMouse") == 0 || fname.find("OnAnimation") == 0 ||
				fname.find("Tick") != std::string::npos || fname.find("OnPaint") == 0 ||
				fname.find("OnFocus") == 0 || fname.find("OnDrag") == 0;
			const bool every = !noise && (
				fname.find("Error") != std::string::npos ||
				fname.find("Popup") != std::string::npos ||
				cname.find("Popup") != std::string::npos ||
				cname.find("Error") != std::string::npos);
			static std::unordered_set<std::string> s_Seen;
			if (every || s_Seen.insert(cname + "::" + fname).second)
				Say("PE " + cname + "::" + fname);
		}
		// MATCHMAKING DUMPS ARE LABELLED WITH THE EVENT THAT ASKED FOR THEM.
		//
		// This used to stamp every one of them "MM-Error", including the ones fired by
		// HandleOnPartyMatchmakingFound - the SUCCESS path, which runs a second before the travel
		// into the match. A log full of "PARTYSTATE MM-Error" therefore read as a string of
		// matchmaking failures when it was matchmaking working, and that is exactly how it was
		// read. The function's own name costs nothing and cannot lie.
		if (fname.find("MatchmakingError") != std::string::npos ||
		    fname.find("PartyMatchmaking") != std::string::npos)
			DumpPartyState(fname.c_str());
		// On the found event, dump the fields the native join path reads.
		// FoundGameIpPort/FoundGamePlayerSessionId are filled by the exe's
		// Cozmo::GameClient::Init callback when a real ticket completes -
		// empty means cozmo.dll never delivered them; populated means the
		// blueprint isn't calling JoinFoundMatchmakingServer.
		if (fname.find("MatchmakingFound") != std::string::npos)
		{
			if (USheikMatchmakingCallbacks* mm = FindLiveObject<USheikMatchmakingCallbacks>())
			{
				auto F2S = [](const FString& s) {
					return (s.Data() && s.Count() > 0)
						? std::string(s.Data(), s.Data() + s.Count() - 1)
						: std::string();
				};
				std::string dump = "FOUND-DUMP bInMM=" + std::to_string(mm->bIsInMatchmaking ? 1 : 0) +
				    " lastStatus=" + std::to_string((int)mm->LastMatchmakingStatus) +
				    " cfg='" + F2S(mm->CurrentMatchConfig) +
				    "' ipport='" + F2S(mm->FoundGameIpPort) +
				    "' psess='" + F2S(mm->FoundGamePlayerSessionId) + "'";
				char cz[160] = {};
				ReadCozmoMatchGlobals(cz, sizeof cz);
				dump += cz;
				Say(dump);
			}
			else Say("FOUND-DUMP no USheikMatchmakingCallbacks");
		}
		if (fname == "JoinFoundMatchmakingServer")
			Say("JoinFoundMatchmakingServer CALLED on " + cname);
	}
	if (fn && fname == "JoinFoundMatchmakingServer")
	{
		PgQueue::NoteJoinCalled();
		// The match we are joining: remember its config for this whole match (Play Again vs
		// Respawn is decided from it - see s_JoinedConfig).
		const std::wstring joined = MatchConfigNow(nullptr);
		if (!joined.empty()) s_JoinedConfig = joined;
		RVLog::Line("MODEGATE", "joining a " + std::string(s_JoinedConfig.begin(), s_JoinedConfig.end()) +
			" match - " + (IsBRConfig(s_JoinedConfig) ? "Play Again on KO" : "native Respawn"));
	}
	if (fn)
	{
		// Connection lost / leaving the map: drop the teammate HUD's links to this
		// map's controller + player states before the teardown frees them (GC crash
		// guard, see ClearTeammateHudLinks).
		if (fname == "HandleNetworkError" || fname == "HandleTravelError" ||
			fname == "ClientReturnToMainMenu" || fname == "ClientReturnToMainMenuWithTextReason" ||
			fname == "ClientWasKicked" || fname == "ClientTravel" || fname == "ClientTravelInternal")
			ClearTeammateHudLinks(fname.c_str(), true);

		// IPv6 travel: the join watch (set-up and arrival are in the world tick, see Ipv6SetupOnce).
#if RVCLIENT_WITH_CONTRIB_MODULES
		{
			if (fname == "JoinFoundMatchmakingServer" && CommunityTab::GameIpv6())
			{
				s_V6JoinAt = 0;
				s_V4JoinWithV6At = 0;
				if (USheikMatchmakingCallbacks* mm = FindLiveObject<USheikMatchmakingCallbacks>())
				{
					const FString& ip = mm->FoundGameIpPort;
					if (ip.Data() && ip.Count() > 1 && ip.Data()[0] == L'[')
					{
						s_V6JoinAt = GetTickCount64();
						Say("IPV6 joining a match over IPv6");
					}
					else
					{
						s_V4JoinWithV6At = GetTickCount64();
						Say("IPV6 joining a match over IPv4 with game IPv6 on");
					}
				}
			}
			else if ((s_V6JoinAt || s_V4JoinWithV6At) && (fname == "HandleNetworkError" || fname == "HandleTravelError"))
			{
				// 2026-11-24: a stable 1.7.84 game on a PC with a global IPv6 address timed out on
				// every IPv4 join to a live server - game IPv6 on, the server's IPv4 address. That case (an IPv6-enabled
				// engine joining an IPv4 address) was never tested. Whichever address failed, go back to the
				// engine's own IPv4-only setting for the rest of the session, so the re-queue joins the way every
				// game did before 1.7.82.
				const ULONGLONG At = s_V6JoinAt ? s_V6JoinAt : s_V4JoinWithV6At;
				if (GetTickCount64() - At < 60000)
				{
					CommunityTab::NoteIpv6JoinFailed();
					const bool Off = PatchExecuteConsoleCmd(L"net.DisableIPv6 1");
					Say(std::string("IPV6 the ") + (s_V6JoinAt ? "IPv6" : "IPv4 (game IPv6 on)") + " join failed (" + fname +
						") - game IPv6 " + (Off ? "turned off" : "could not be turned off") + ", IPv4 only for the rest of this session");
				}
				s_V6JoinAt = 0;
				s_V4JoinWithV6At = 0;
			}
		}
#endif

		// Match-world tracking for Play Again: a new match or the lobby starts clean.
		if (fname == "ReceiveBeginPlay" && (cname.find("GameState") != std::string::npos ||
			cname.find("SheikFrontend") != std::string::npos))
		{
			s_EomShownThisMatch = false;
			s_EomConfig.clear();
			if (TestKeeperEnabled()) DeleteFileW(WinnerMarkerPath().c_str());
			s_EomRoundOver = false;
		}
		else if (fname == "ShowScreen" && cname.find("ScreenEOM") != std::string::npos)
		{
			s_EomShownThisMatch = true;
			s_EomConfig = MatchConfigNow(obj);
			// Diagnosis (-RVNativeDiagnostics=1 only): dump every EOM graph once so the
			// in-match Play Again gate (hotfix / party / leader checks) is visible.
			static bool s_EomDumped = false;
			if (NativeDiagnosticsEnabled() && !s_EomDumped)
			{
				s_EomDumped = true;
				for (UFunction* f : UObject::FindObjects<UFunction>())
					if (f && f->GetFullName().find("WBP_Sheik_ScreenEOM_C.") != std::string::npos)
						DumpFunctionScript(f);
			}
		}
		// Fallback only: the server now keeps finished BR rounds in WaitingToEnd
		// (bDontGoToFreeRoamWhenRoundEnds), where the EOM shows its own Play Again (F).
		// If a server still drops the round to FreeRoam, the EOM offers Respawn instead -
		// then we show the Play Again prompt ourselves (see the swap below).
		else if (fname == "OnGameFlowStateChanged" && parms && cname.find("ScreenEOM") != std::string::npos &&
			*reinterpret_cast<const uint8_t*>(parms) == 0 /*EGFS_FreeRoamMode*/)
		{
			s_EomRoundOver = true;
		}
		else if (s_PlayAgainSearching &&
			(fname == "OnMatchmakingCancelled" || fname == "JoinFoundMatchmakingServer" ||
			 fname == "OnPartyMatchmakingError" || fname == "EventHandleOnPartyMatchmakingError" ||
			 (fname == "CancelMatchmaking" && cname.find("MatchmakingCallbacks") != std::string::npos)))
		{
			s_PlayAgainSearching = false;   // cancelled, failed (e.g. the game's own queue time limit) or travelling
			if (fname != "JoinFoundMatchmakingServer")
				RestoreMatchConnectionTimeout();   // no match coming: notice the dead server normally
		}
		else if (fname == "HandleNetworkError" && cname.find("SheikGameInstance") != std::string::npos)
		{
			static bool s_Dumped = false;
			if (NativeDiagnosticsEnabled() && !s_Dumped) { s_Dumped = true; DumpFunctionScript(fn); }
			if (s_PlayAgainSearching)
			{
				Say("PLAYAGAIN old server gone (restart) - keeping the Play Again search, skipping HandleNetworkError");
				return;
			}
		}
		// After the end-of-match screen in a BR match (KO'd, or the round is over and
		// the game fell back to post-match free roam), "Respawn" means Play Again:
		// BR has no respawning, and the server restarts for the next match anyway.
		// Warm-up deaths (no EOM yet), Playground and any unknown config keep the
		// native respawn untouched.
		else if (s_EomShownThisMatch && !IsPlaygroundWorld() && IsBRMatchNow(s_EomConfig) &&
			(fname == "RespawnCharacter" || fname == "ServerRequestRespawn"))
		{
			StartPlayAgain("Respawn->Play Again", nullptr);
			return;   // swallow the respawn
		}
	}
	// ---- the game's own StartMatchmaking ------------------------------------------------
	//
	// THE CRASH. A create/join confirmed on the game's own Settings > Social screens reaches
	// this native call, and the game dies in FAsyncPurge on the way into the match. The
	// launcher path (RVQueueCustomMatch -> TickCustomMatchRequest) calls StartMatchmaking with
	// exactly the same parameters and works, so the difference is when and from where it is
	// called, not what is asked for.
	//
	// So: print every field of the request, then hand a RESTRICTED one to the path that works
	// and swallow the game's own call. Ordinary (public) matchmaking is only logged - it is
	// forwarded untouched, which also makes the two requests directly comparable in the log.
	//
	// Set RVCustomMatchDryRun.flag next to the exe to log a custom request and go no further -
	// the game's call is still swallowed, so nothing travels and the screen stays open.
	if (fn && parms && !t_RVOwnCall && fname == "StartMatchmaking")
	{
		// Read the blob only when it is the size the SDK struct says (ParmsSize at the measured
		// +0xB6; the SDK's own UFunction offsets are wrong for this build). A mismatch means a
		// different layout - forward untouched rather than read past the caller's parameters.
		const auto* rawFn = reinterpret_cast<const unsigned char*>(fn);
		const uint16_t parmsSize = *reinterpret_cast<const uint16_t*>(rawFn + 0xB6);
		if (parmsSize == sizeof(USheikMatchmakingCallbacks_StartMatchmaking_Params))
		{
			auto* p = reinterpret_cast<USheikMatchmakingCallbacks_StartMatchmaking_Params*>(parms);
			const std::string cfg = NarrowFStr(p->MatchConfig);
			const std::string code = NarrowFStr(p->RestrictedSessionGameCode);
			const bool create = p->bShouldCreateRestrictedGame != 0;
			const bool restricted = create || !code.empty();
			Say(std::string("MMREQ native StartMatchmaking: config='") + cfg +
				"' create=" + (create ? "1" : "0") + " code='" + code + "' joinTimer=" +
				std::to_string(p->TimeToRestrictGameSession) + " openToPublic=" +
				(p->RestrictedSessionOpenToPublic ? "1" : "0") +
				" restricted=" + (restricted ? "1" : "0") +
				" parmsSize=" + std::to_string(parmsSize));
			if (restricted)
			{
				static const bool s_dry = DevFlagPresent(L"RVCustomMatchDryRun.flag");
				if (s_dry)
				{
					Say("MMREQ dry run - not forwarded, nothing travels");
					return;
				}
				// The caller reads ReturnValue/Error out of this same blob, so answer the call
				// as accepted even though the game's own implementation never runs.
				std::string use = cfg;
				if (use.empty()) use = SelectedMatchModeConfig();
				if (use.empty()) use = std::string(kModeConfigs[0]);
				p->ReturnValue = true;
				p->Error = FSheikError{};
				g_MatchModeScanUntil = 0;   // a travel is coming: stop reading the object array
				RVQueueCustomMatch(use, code, p->TimeToRestrictGameSession,
					p->RestrictedSessionOpenToPublic != 0, create);
				Say("MMREQ rerouted to the launcher path (the game's own call is not forwarded)");
				return;
			}
		}
		else
		{
			static bool s_saidSize = false;
			if (!s_saidSize)
			{
				s_saidSize = true;
				Say("MMREQ StartMatchmaking params size " + std::to_string(parmsSize) +
					" is not the known layout - forwarded untouched");
			}
		}
	}

	// The Create / Join screens hand their handler an EMPTY MatchConfig when the Match Mode list
	// has no options. We used to fill it in here with SetEngineFString - that worked, but every
	// create that did it was followed seconds later by an FAsyncPurge (GC) crash at the same
	// address, so we no longer write into the game's own parameters. The backend defaults a
	// blank restricted config instead (CUSTOM_DEFAULT_CONFIG in cozmo-server.js).
	//
	// That left the crash itself. An empty config still reached the game's own StartMatchmaking,
	// and THAT is what dies in FAsyncPurge on the way into the match - proven by contrast on one
	// build, one backend ('battleroyale-duo-restricted' loads Island_P_2, '' faults every time).
	// Defaulting it backend-side fixes the server's view, never the client's.
	//
	// So stop it at the door: when the handler is about to run with no config, do NOT forward the
	// event. The game's handler never runs, StartMatchmaking is never called with a blank config,
	// and there is nothing to crash. The screen stays open and the player is told why.
	//
	// JOIN needs it too. This used to say a blank config on JOIN had never been shown to fault,
	// because the host's reservation carries the mode. That is true of the BACKEND - it places a
	// join by its invite CODE, not by the config - but not of the client: Social > Join hands the
	// handler an empty MatchConfig and the game's own StartMatchmaking refuses it before anything
	// is sent, which is the "Matchmaking Failed / MM-10-1" box (seen 2026-10-24, code 758758).
	// So both paths get a config filled in; only the offset of the parameter differs.
	// ---- a native restricted create / join ------------------------------------------------
	//
	// The game's own handler does the work - starts matchmaking, closes its screen, travels - just as
	// it does for every other menu, so the menus and navigation stay the game's. Two things are ours:
	// CustomMatch refuses a duplicate or invalid confirm (one press arrives several times), and a
	// blank MatchConfig is replaced with the restricted config chosen on the Match Mode row, written
	// in engine memory so the game frees it normally. See CustomMatch.h.
	//
	// One press is a CHAIN: the screen's own handler (WBP_Sheik_Screen{Start,Join}RestrictedMatch_C)
	// closes the screen and relays through Social_Settings (called twice, by two bindings),
	// ScreenSettings and FrontendPersistentScreen to ScreenLandingPage, which starts matchmaking.
	// The gate sits at the HEAD of that chain and nowhere else. Refusing a call further down -
	// after the screen has already closed itself - left the game's UI half-handled, and the next
	// garbage collection destroyed an object twice: the FAsyncPurge crash, on every real click
	// (2026-10-26, codes 812548, 486448, 951951). Every call below the head reaches the game.
	if (fn && parms && (fname == "HandleStartRestrictedMatchConfirmed" ||
	                    fname == "HandleJoinRestrictedMatchConfirmed") &&
		(cname.find("ScreenStartRestrictedMatch") != std::string::npos ||
		 cname.find("ScreenJoinRestrictedMatch") != std::string::npos))
	{
		const bool isCreate = (fname[6] == 'S');   // HandleStart... vs HandleJoin...
		// Start: FString InviteCode, int32 JoinTimer, bool Backfill, FString MatchConfig
		// Join : FString InviteCode, FString MatchConfig
		auto* raw = static_cast<unsigned char*>(parms);
		const size_t cfgOffset = isCreate ? 0x18 : 0x10;
		const std::string code = NarrowFStr(*reinterpret_cast<const FString*>(raw));
		const std::string given = NarrowFStr(*reinterpret_cast<const FString*>(raw + cfgOffset));
		const int joinTimer = isCreate ? *reinterpret_cast<const int32_t*>(raw + 0x10) : 0;
		// A create takes its mode from the game's own Match Mode row. A join's screen has no mode
		// row; CustomMatch gives it a valid restricted config (the backend places a join by code).
		std::string cfg = given;

		std::string why;
		if (!CustomMatch::Request(isCreate ? CustomMatch::Kind::Create : CustomMatch::Kind::Join,
		                         CustomMatch::Origin::NativeScreen, cfg, code, joinTimer, false, &why))
		{
			// The second half of the same press is swallowed quietly. Anything else is a press the
			// player made and is told about - a silent refusal looks like a dead button. Either way
			// the handler does not run, so nothing is started twice.
			if (why.find("already in flight") == std::string::npos)
			{
				const bool busy = why.find("busy:") != std::string::npos ||
				                  why.find("already matchmaking") != std::string::npos;
				const std::wstring body = busy
					? L"A custom match is already starting. Wait for it to finish, then try again."
					: std::wstring(why.begin(), why.end());
				static ULONGLONG s_told = 0;
				const ULONGLONG nowT = GetTickCount64();
				if (nowT >= s_told)
				{
					s_told = nowT + 3000;
					Notice::Show(L"Could not start the match", body);
				}
			}
			return;
		}
		if (cfg != given)
		{
			const std::wstring w(cfg.begin(), cfg.end());
			const bool ok = SetEngineFString(raw + cfgOffset, w.c_str(), static_cast<int32_t>(w.size()) + 1);
			Say("CM: handed the game's handler MatchConfig=" + cfg + (ok ? "" : " - FAILED to write it"));
			if (!ok) { CustomMatch::Cancel("could not write the match config"); return; }
		}
		// fall through: the game's own handler runs below
	}

	// Forward through a fault guard: a ProcessEvent dispatch that faults during
	// widget/party teardown (frontend re-entry) would otherwise crash the lobby.
	// On fault, skip the call and log the offender once per second.
	// Where it faulted, too (module + offset, exception code): the skipped call is the game's own, and
	// finding why it faults lets the game do the work natively (e.g. the party screen's OnPartyPlayerLeft
	// after a kick, which left the kicked player on "Waiting On Party Leader").
	void* faultAt = nullptr;
	DWORD faultCode = 0;
	const int ForwardFaulted = ForwardCaptureFault(obj, fn, parms, &faultAt, &faultCode);
	if (ForwardFaulted)
	{
		static ULONGLONG s_GuardLog = 0;
		const ULONGLONG now = GetTickCount64();
		if (now >= s_GuardLog)
		{
			s_GuardLog = now + 1000;
			char code[16];
			sprintf_s(code, "%08lX", faultCode);
			Say("PE forward faulted (guarded) - " + cname + "::" + fname + " skipped - at " +
				(faultAt ? DescribeCodeAddress(faultAt) : std::string("?")) + " code " + code);
		}
	}
#if RVCLIENT_WITH_CONTRIB_MODULES
	else if (!t_RVOwnCall)
		StatsOverlay::OnPostProcessEvent(obj, fn, parms);
#endif
	if (!ForwardFaulted && !t_RVOwnCall) PgQueue::OnPost(obj, fn);

	// Restricted Matches in the game's OWN Settings > Social page. Those buttons are gated on
	// WBP_Sheik_Social_Settings_C::IsCrossplayEnabled, which ultimately asks the platform for
	// ESheikUserPrivilege::CrossPlay. There is no platform behind the backend, so that privilege -
	// and Multiplayer and Communications with it - always reads false (measured: PRIVPROBE
	// Multiplayer=no CrossPlay=no Communications=no). Every player here is PC on one backend, so
	// the platform difference the gate exists for cannot arise.
	// These are BLUEPRINT functions, so they come through ProcessEvent and their return value can
	// simply be answered after the original runs - no patching, and the same technique the party
	// gates already use. ShouldDisable* writes its answer to an out-param, not a return value.
	// Diagnostic: what does the Restricted Matches UI actually call? The overrides below never
	// fired, so log every function on any Social/Settings/Party widget while we find the real gate.
	// The gates the Restricted Matches graph consults are native UFunctions on the Sheik
	// managers (SheikPartyManager, SheikMatchmakingCallbacks, SheikWalletSystem,
	// SheikUITitleStorageInterface, SheikGameInstance) - Blueprint calls those through
	// ProcessEvent, so they ARE interceptable. The earlier filter only covered the widget
	// classes and missed every one of them. Log the bool each returns: the gate is whichever
	// one comes back false right before the popup. ReturnValueOffset is at +0xB8 on this
	// build (the SDK's UFunction offsets are shifted here; see the ParmsSize note).
	if (fn && (cname.compare(0, 5, "Sheik") == 0 ||
	           cname.find("Social") != std::string::npos ||
	           cname.find("Settings") != std::string::npos ||
	           cname.find("RestrictedMatch") != std::string::npos ||
	           cname.find("PartySystem") != std::string::npos))
	{
		// Drop the per-frame noise (it was crowding out the click handlers at 50ms), log the rest
		// unthrottled so a button press shows its whole call burst.
		static const char* const kNoise[] = {
			"RefreshPartyMemberInfo", "OnMouse", "OnAnimation", "Tick", "ExecuteUbergraph",
			"OnGainFocus", "OnLoseFocus", "PreConstruct", "GetNavigableWidgets", "UpdateIsInParty"
		};
		bool noisy = false;
		for (const char* n : kNoise) if (fname.find(n) != std::string::npos) { noisy = true; break; }
		if (!noisy)
		{
			std::string ret;
			if (parms)
			{
				const auto* fraw = reinterpret_cast<const unsigned char*>(fn);
				const uint16_t parmsSize = *reinterpret_cast<const uint16_t*>(fraw + 0xB6);
				const uint16_t retOff    = *reinterpret_cast<const uint16_t*>(fraw + 0xB8);
				// a 1-byte return at the end of the blob is the bool the graph branches on
				if (parmsSize && retOff && retOff + 1 == parmsSize)
					ret = std::string(" ret=") +
					      (static_cast<const unsigned char*>(parms)[retOff] ? "TRUE" : "false");
			}
			Say("UIWATCH " + cname + "::" + fname + ret);
		}
	}
	if (fn && fname == "ShowScreen" && cname.find("ScreenSocialMenu") != std::string::npos)
		g_SelfTestSawSocialMenu = true;   // the self-test's proof that the Social menu really opened
	if (fn && obj && cname.find("RestrictedMatchCreationDetails") != std::string::npos)
		RememberCreationDetailsWidget(obj);
	// The Create screen is about to show: let its Match Mode panels fetch the config list again,
	// so the game builds its own row from real restricted configs. See RefetchCreateScreenConfigs.
	if (fn && fname == "ShowScreen" &&
	    cname.find("ScreenStartRestrictedMatch") != std::string::npos)
	{
		RefetchCreateScreenConfigs();
		// Max Players / Bots / Launch When Full go under its Match Mode row once the screen is up
		// (TickCustomMatchRequest, a moment later - not from inside the screen's own ShowScreen).
		g_CreateRowsAttachAt = GetTickCount64() + 400;
	}

	if (fn && parms && cname.find("Social_Settings") != std::string::npos && !BisectOff("socialpe"))
	{
		// Remember the live widget: looking it up by class path did not match, and this is the
		// object itself. RefreshRestrictedButtons re-runs the button updates on it.
		if (obj) RememberSocialSettingsWidget(obj);
		if (fname == "IsCrossplayEnabled")
		{
			auto* r = static_cast<uint8_t*>(parms);
			if (*r == 0)
			{
				*r = 1;
				static ULONGLONG s_log = 0;
				const ULONGLONG now = GetTickCount64();
				if (now >= s_log) { s_log = now + 5000; Say("CUSTOMMATCH: answered IsCrossplayEnabled=true for the Restricted Matches UI"); }
			}
		}
		// The Create / Join presses. See NavigateToRestrictedScreen for why this is the
		// interception point rather than the gate itself.
		// NOTE: we used to navigate to the Create/Join screens ourselves here, and close the
		// refusal popup, because the buttons refused. Both gates are fixed now
		// (the RestrictedMatchEntitlement name + the CrossPlay privilege), so the game opens its
		// own screens - and navigating a second time gave a screen whose ubergraph never filled
		// MatchConfigs, which is why Match Mode came up empty. Same shape as the double
		// StartMatchmaking bug. Left as a press marker only.
		else if (fname.compare(0, 29, "BndEvt__RestrictedMatchCreate") == 0 ||
		         fname.compare(0, 27, "BndEvt__RestrictedMatchJoin") == 0)
		{
			static ULONGLONG s_press = 0;
			const ULONGLONG now = GetTickCount64();
			if (now >= s_press)
			{
				s_press = now + 1000;
				Say(std::string("CUSTOMMATCH: ") +
					(fname.compare(0, 29, "BndEvt__RestrictedMatchCreate") == 0 ? "create" : "join") +
					" pressed - the game opens its own screen");
			}
		}
		// The native screen confirmed: take the code the player typed and run the custom
		// match through the path that already works (TickCustomMatchRequest).
		else if (fname == "HandleStartRestrictedMatchConfirmed" ||
		         fname == "HandleJoinRestrictedMatchConfirmed")
		{
			const bool create = (fname[6] == 'S');   // HandleStart... vs HandleJoin...
			// Start: FString InviteCode, int32 JoinTimer, bool Backfill, FString MatchConfig
			// Join : FString InviteCode, FString MatchConfig
			const auto* p = static_cast<const unsigned char*>(parms);
			const auto* code = reinterpret_cast<const FString*>(p);
			const auto* cfg  = reinterpret_cast<const FString*>(p + (create ? 0x18 : 0x10));
			const int joinTimer = create ? *reinterpret_cast<const int32_t*>(p + 0x10) : 0;
			const bool backfill = create && p[0x14] != 0;
std::string codeA, cfgA;
		if (code && code->Data()) for (int i = 0; i < code->Count() && code->Data()[i]; ++i) codeA += (char)code->Data()[i];
		if (cfg && cfg->Data())  for (int i = 0; i < cfg->Count()  && cfg->Data()[i];  ++i) cfgA  += (char)cfg->Data()[i];
		Say(std::string("CUSTOMMATCH confirmed: ") + (create ? "create" : "join") +
			" code='" + codeA + "' config='" + cfgA + "' joinTimer=" +
			std::to_string(joinTimer) + " backfill=" + (backfill ? "1" : "0"));

		// Prep globals so Hook_TravelOptionsSink sees the custom match context
		g_CustomConfig = cfgA;
		g_CustomCode = codeA;
		g_CustomJoinTimer = joinTimer;
		g_CustomOpenToPublic = false;
		g_CustomCreate = create;

		// Deliberately does NOT start the match: the native screens now reach their own
			// StartMatchmaking (the entitlement name and the CrossPlay privilege were the real
			// gates, both fixed). Queuing ours as well meant two concurrent StartMatchmaking
			// calls and a "Matchmaking Failed" popup - and this handler fires twice anyway,
			// once per widget that binds the delegate. Logged only.
		}
		else if (fname == "ShouldDisableRestrictedMatchCreateandJoinButtons" ||
		         fname == "ShouldDisableCopyInviteCodeButton")
		{
			auto* d = static_cast<uint8_t*>(parms);   // bool* ShouldDisable (out)
			if (*d != 0)
			{
				*d = 0;
				static ULONGLONG s_log2 = 0;
				const ULONGLONG now = GetTickCount64();
				if (now >= s_log2) { s_log2 = now + 5000; Say("CUSTOMMATCH: enabled the Restricted Matches buttons (" + fname + ")"); }
			}
		}
	}

	// Test launcher: winner -> marker file (UWBP_Sheik_ScreenEOM_C::LocalPlayerIsWinner @0x5F1).
	if (fn && obj && TestKeeperEnabled() && cname.find("ScreenEOM") != std::string::npos &&
		(fname == "ShowScreen" || fname == "OnLegendShown" || fname == "OnRoundFinished_cb") &&
		ReadBoolAt(obj, 0x5F1))
	{
		const std::wstring path = WinnerMarkerPath();
		if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
			Say("TESTKEEPER this client won - winner marker written");
		}
	}

	// End-of-match "Play Again" (F / button on the KO'd-spectate screen): the native
	// handler above runs but never reaches StartMatchmaking on this backend.
	if (fn && fname == "OnMatchmakingPressed" && cname.find("ScreenEOM") != std::string::npos)
		StartPlayAgain("Play Again", obj);

	// BR round over: the EOM falls back to its free-roam "Respawn (Tab)" prompt. Show
	// the screen's own Play Again prompt (Prompt_Matchmaking @0x568 - native label and
	// F key) instead and hide Respawn (@0x580); F is then handled by
	// MaybePollPlayAgainKey. Re-applied whenever the screen rebuilds its prompts, and
	// left alone once a search runs (the game swaps in its queued panel itself).
	// Playground is untouched.
	if (fn && obj && cname.find("ScreenEOM") != std::string::npos && s_EomRoundOver &&
		s_EomShownThisMatch && IsBRMatchNow(s_EomConfig) &&
		(fname == "ShowScreen" || fname == "OnLegendShown" || fname == "OnGameFlowStateChanged" ||
		 fname == "OnRoundFinished_cb" || fname == "OnGainFocus"))
	{
		USheikMatchmakingCallbacks* mm = FindLiveObject<USheikMatchmakingCallbacks>();
		if (!(mm && mm->bIsInMatchmaking))
		{
			SetWidgetVisibility(ReadObjPtr(obj, 0x580), 1 /*Collapsed*/);
			UObject* child = ReadObjPtr(obj, 0x568);
			SetWidgetVisibility(child, 0 /*Visible*/);
			// Make sure its containers are showing too (up to the screen root).
			static UFunction* s_SetActive = UObject::FindObject<UFunction>("Function UMG.WidgetSwitcher.SetActiveWidget");
			for (int depth = 0; child && depth < 6; ++depth)
			{
				UObject* slot = ReadObjPtr(child, 0x28);          // UWidget::Slot
				UObject* parent = slot ? ReadObjPtr(slot, 0x28) : nullptr;   // UPanelSlot::Parent
				if (!parent) break;
				if (s_SetActive && parent->IsA(UWidgetSwitcher::StaticClass()))
				{
					struct { UObject* Widget; } sp{ child };
					GuardedProcessEvent(parent, s_SetActive, &sp);
				}
				SetWidgetVisibility(parent, 4 /*SelfHitTestInvisible*/);
				child = parent;
			}
		}
	}
}

static void InstallProcessEventHook()
{
	static bool s_Installed = false;
	if (s_Installed) return;
	UObject* any = UObject::FindObject<UObject>();
	if (!any) return;
	auto PE = (ProcessEventFn)GetVFunction<void(*)(UObject*, UFunction*, void*)>(
		any, PROCESS_EVENTS_INDEX);
	if (!PE) return;
	if (MH_CreateHook(PE, &PatchProcessEvent,
	                  reinterpret_cast<LPVOID*>(&g_OrigProcessEvent)) == MH_OK &&
	    MH_EnableHook(PE) == MH_OK)
	{
		s_Installed = true;
		Say("ProcessEvent connected (PD-012 DoLogoutError swallow)");
	}
}

// ---------------------------------------------------------------------------
// Native team-state mirror (read-only). The DS (Beta Version/dllmain.cpp)
// writes AIGPlayerState::TeamID/bIsTeamLeader/PartyMemberID and builds
// AIGGameState::TeamsInMatch (via ExecAssignTeams or RegisterNativePartyTeam)
// at the exact same offsets on both sides, since client and server share one
// binary. Reading them here from the CLIENT'S OWN replicated state answers
// "did the DS's team write ever arrive?" without needing DS log access -
// same offsets dllmain.cpp uses (kTeamIDOffset/kTeamLeaderOffset/
// kPartyMemberOffset = 0x038C/0x039C/0x03A0 on AIGPlayerState;
// CurrentTeamMode = 0x4D0 and TeamsInMatch = 0x3C0, FTeamInfo stride 0x48,
// Teammates +0x10, TeamGuid +0x20, on AIGGameState).
// ---------------------------------------------------------------------------
struct PsTeamFields { uint32_t teamId[4]; uint8_t leader; int32_t partyMemberId; bool ok; };

static PsTeamFields ReadPsTeamFieldsLeaf(void* ps)
{
	PsTeamFields out{};
	__try
	{
		const uint8_t* base = reinterpret_cast<const uint8_t*>(ps);
		memcpy(out.teamId, base + 0x038C, sizeof(out.teamId));
		out.leader = *(base + 0x039C);
		out.partyMemberId = *reinterpret_cast<const int32_t*>(base + 0x03A0);
		out.ok = true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { out.ok = false; }
	return out;
}

// ---- test PCs only (-RVPadJumpMaster): one controller, several game windows ---------------------
// Windows hands a gamepad to EVERY program, so two test clients on one PC both move on one stick.
// With the switch, only the client whose player is the team's jump master (team leader) reads the
// pad; the others see it idle (connected, nothing pressed - no "controller disconnected" popups).
// No team yet (menu, loading, Solos before teams exist): the pad belongs to the window in front.
namespace PadJumpMaster
{
	typedef DWORD(WINAPI* XInputGetStateFn)(DWORD, XINPUT_STATE*);
	static XInputGetStateFn s_Orig = nullptr;
	static std::atomic<int> s_Mine{ -1 };   // 1 = jump master here, 0 = a teammate leads, -1 = no team yet

	static bool On()
	{
		static const bool on = TestArg(L"-RVPadJumpMaster") != nullptr;
		return on;
	}

	// -RVNoGamepad (test PCs): this window never reads the controller - one tester plays with the pad, the
	// other with keyboard and mouse, whichever window is in front.
	static bool NoPad()
	{
		static const bool no = TestArg(L"-RVNoGamepad") != nullptr;
		return no;
	}

	static bool ForegroundIsOurs()
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(GetForegroundWindow(), &pid);
		return pid == GetCurrentProcessId();
	}

	// -RVPadSlotFile="<path>" (streaming seats, test builds): several game windows share one Windows desktop,
	// and every one of them would read every pad. The booking service writes the XInput slot (0-3) of this
	// seat's own stream pad into the file, or "-" while it has none. The game then sees only that pad, as
	// pad 0; every other slot reads as unplugged and vibration goes to that pad only.
	typedef DWORD(WINAPI* XInputSetStateFn)(DWORD, XINPUT_VIBRATION*);
	typedef DWORD(WINAPI* XInputGetCapsFn)(DWORD, DWORD, XINPUT_CAPABILITIES*);
	typedef void(WINAPI* XInputEnableFn)(BOOL);
	static XInputSetStateFn s_OrigSet = nullptr;
	static XInputGetCapsFn s_OrigCaps = nullptr;
	static XInputEnableFn s_OrigEnable = nullptr;
	static std::atomic<int> s_SeatSlot{ -1 };

	static const std::wstring& SeatSlotFile()
	{
		static const std::wstring path = TestArg(L"-RVPadSlotFile=") ? ReadCommandLineOption(L"-RVPadSlotFile") : std::wstring();
		return path;
	}

	static int ReadSeatSlot(const std::wstring& path)
	{
		const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE) return -1;
		char buf[4] = {};
		DWORD n = 0;
		const BOOL ok = ReadFile(f, buf, 1, &n, nullptr);
		CloseHandle(f);
		return ok && n == 1 && buf[0] >= '0' && buf[0] <= '3' ? buf[0] - '0' : -1;
	}

	static BOOL CALLBACK NudgeWindow(HWND hwnd, LPARAM)
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		if (pid == GetCurrentProcessId()) PostMessageW(hwnd, WM_DEVICECHANGE, 0x0007 /*DBT_DEVNODES_CHANGED*/, 0);
		return TRUE;
	}

	static DWORD WINAPI SeatSlotWatch(LPVOID)
	{
		for (;;)
		{
			const int slot = ReadSeatSlot(SeatSlotFile());
			if (s_SeatSlot.exchange(slot) != slot)
			{
				Say(slot < 0 ? std::string("PADSEAT no stream pad assigned - the game sees no controller")
					: "PADSEAT this seat's stream pad is XInput slot " + std::to_string(slot));
				// The engine re-polls an unplugged slot only after a device change, so tell it one happened.
				EnumWindows(&NudgeWindow, 0);
			}
			Sleep(300);
		}
	}

	static DWORD WINAPI SetDetour(DWORD index, XINPUT_VIBRATION* vibration)
	{
		if (!s_OrigSet) return ERROR_DEVICE_NOT_CONNECTED;
		if (SeatSlotFile().empty()) return s_OrigSet(index, vibration);
		const int slot = s_SeatSlot.load(std::memory_order_relaxed);
		return index == 0 && slot >= 0 ? s_OrigSet(static_cast<DWORD>(slot), vibration) : ERROR_DEVICE_NOT_CONNECTED;
	}

	static DWORD WINAPI CapsDetour(DWORD index, DWORD flags, XINPUT_CAPABILITIES* caps)
	{
		if (!s_OrigCaps) return ERROR_DEVICE_NOT_CONNECTED;
		if (SeatSlotFile().empty()) return s_OrigCaps(index, flags, caps);
		const int slot = s_SeatSlot.load(std::memory_order_relaxed);
		return index == 0 && slot >= 0 ? s_OrigCaps(static_cast<DWORD>(slot), flags, caps) : ERROR_DEVICE_NOT_CONNECTED;
	}

	// The game's legacy XInput library neutralizes pad state after losing window focus.
	// Keep it enabled only in an isolated seat process, where GetState still filters to its assigned slot.
	static void WINAPI SeatEnableDetour(BOOL)
	{
		s_OrigEnable(TRUE);
	}

	static DWORD WINAPI Detour(DWORD index, XINPUT_STATE* state)
	{
		if (!SeatSlotFile().empty())
		{
			const int slot = s_SeatSlot.load(std::memory_order_relaxed);
			if (index != 0 || slot < 0 || !s_Orig) return ERROR_DEVICE_NOT_CONNECTED;
			index = static_cast<DWORD>(slot);
		}
		const DWORD r = s_Orig ? s_Orig(index, state) : ERROR_DEVICE_NOT_CONNECTED;
		if (r != ERROR_SUCCESS || !state) return r;
		if (NoPad()) { ZeroMemory(&state->Gamepad, sizeof(state->Gamepad)); return r; }   // connected, nothing pressed
		VoiceControls::FilterController(index, state);
		if (!On()) return r;
		const int mine = s_Mine.load(std::memory_order_relaxed);
		if (mine == 1 || (mine < 0 && ForegroundIsOurs())) return r;
		ZeroMemory(&state->Gamepad, sizeof(state->Gamepad));   // still connected, nothing pressed
		return r;
	}

	// Our player's team fields: 1 leader, 0 member of a team with another leader, -1 no team known.
	static int LeaderLeaf()
	{
		__try
		{
			UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
			if (!w || !w->OwningGameInstance) return -1;
			auto& players = w->OwningGameInstance->LocalPlayers;
			if (players.Count() < 1 || !players[0] || !players[0]->PlayerController) return -1;
			const uint8_t* ps = reinterpret_cast<const uint8_t*>(players[0]->PlayerController->PlayerState);
			if (!ps) return -1;
			const uint32_t* team = reinterpret_cast<const uint32_t*>(ps + 0x038C);   // AIGPlayerState::TeamID
			if (!(team[0] | team[1] | team[2] | team[3])) return -1;
			return *(ps + 0x039C) ? 1 : 0;                                          // bIsTeamLeader
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	}

	static void Tick(ULONGLONG now)
	{
		static ULONGLONG s_Next = 0;
		if (!On() || now < s_Next) return;
		s_Next = now + 500;
		const int mine = LeaderLeaf();
		if (s_Mine.exchange(mine) != mine)
			Say(std::string("PADMASTER controller ") + (mine == 1 ? "is OURS - this player is the jump master"
				: mine == 0 ? "ignored - a teammate is the jump master" : "follows the window in front (no team yet)"));
	}

	static void Install()
	{
		const bool seat = !SeatSlotFile().empty();
		if (!On() && !NoPad() && !seat && !VoiceControls::Enabled()) return;
		HMODULE m = GetModuleHandleA("XINPUT1_3.dll");
		void* target = m ? reinterpret_cast<void*>(GetProcAddress(m, "XInputGetState")) : nullptr;
		if (seat)
		{
			void* setTarget = m ? reinterpret_cast<void*>(GetProcAddress(m, "XInputSetState")) : nullptr;
			void* capsTarget = m ? reinterpret_cast<void*>(GetProcAddress(m, "XInputGetCapabilities")) : nullptr;
			void* enableTarget = m ? reinterpret_cast<void*>(GetProcAddress(m, "XInputEnable")) : nullptr;
			const bool ok = target && setTarget && capsTarget && enableTarget &&
				MH_CreateHook(setTarget, reinterpret_cast<void*>(&SetDetour), reinterpret_cast<void**>(&s_OrigSet)) == MH_OK &&
				MH_CreateHook(capsTarget, reinterpret_cast<void*>(&CapsDetour), reinterpret_cast<void**>(&s_OrigCaps)) == MH_OK &&
				MH_CreateHook(target, reinterpret_cast<void*>(&Detour), reinterpret_cast<void**>(&s_Orig)) == MH_OK &&
				MH_CreateHook(enableTarget, reinterpret_cast<void*>(&SeatEnableDetour), reinterpret_cast<void**>(&s_OrigEnable)) == MH_OK &&
				MH_EnableHook(setTarget) == MH_OK && MH_EnableHook(capsTarget) == MH_OK && MH_EnableHook(target) == MH_OK &&
				MH_EnableHook(enableTarget) == MH_OK;
			if (!ok)
			{
				// Never fall back to reading every pad: that would let this seat drive another player's game.
				Say("PADSEAT could not hook XInput - closing so this seat cannot read other players' pads");
				TerminateProcess(GetCurrentProcess(), 3);
			}
			s_OrigEnable(TRUE);
			s_SeatSlot.store(ReadSeatSlot(SeatSlotFile()));
			if (HANDLE t = CreateThread(nullptr, 0, &SeatSlotWatch, nullptr, 0, nullptr)) CloseHandle(t);
			Say("PADSEAT background input enabled for this seat's stream pad (" + std::to_string(s_SeatSlot.load()) + ")");
			return;
		}
		if (target && MH_CreateHook(target, reinterpret_cast<void*>(&Detour), reinterpret_cast<void**>(&s_Orig)) == MH_OK &&
			MH_EnableHook(target) == MH_OK)
			Say(NoPad() ? "PADMASTER -RVNoGamepad: this window ignores the controller" : On() ? "PADMASTER on: only the jump master's window reads the controller" : "VOICEUI controller input filter ready");
		else
			Say("PADMASTER could not hook XInputGetState - every window reads the controller");
	}
}

struct TeamInfoDiag { uint32_t guid[4]; int32_t mateCount; };
struct GsTeamFields
{
	uint8_t teamMode;
	int32_t teamsCount;
	TeamInfoDiag teams[8];
	int teamsFilled;
	bool ok;
};

static GsTeamFields ReadGsTeamFieldsLeaf(void* gs)
{
	GsTeamFields out{};
	__try
	{
		const uint8_t* base = reinterpret_cast<const uint8_t*>(gs);
		out.teamMode = *(base + 0x4D0);
		const uint8_t* tim = base + 0x03C0;
		void* arrPtr = *reinterpret_cast<void* const*>(tim);
		int32_t count = *reinterpret_cast<const int32_t*>(tim + 8);
		out.teamsCount = count;
		if (arrPtr && count > 0 && count <= 64)
		{
			int n = count < 8 ? count : 8;
			for (int i = 0; i < n; ++i)
			{
				const uint8_t* team = reinterpret_cast<const uint8_t*>(arrPtr) + static_cast<size_t>(i) * 0x48;
				memcpy(out.teams[i].guid, team + 0x20, sizeof(out.teams[i].guid));
				out.teams[i].mateCount = *reinterpret_cast<const int32_t*>(team + 0x10 + 8);
			}
			out.teamsFilled = n;
		}
		out.ok = true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { out.ok = false; }
	return out;
}

static void DumpNativeTeamState(const char* why)
{
	ASheikGameStateBR* gs = FindLiveObject<ASheikGameStateBR>();
	if (!gs)
	{
		Say(std::string("TEAMSTATE ") + why + ": no GameState");
		return;
	}
	GsTeamFields gsf = ReadGsTeamFieldsLeaf(gs);
	if (!gsf.ok)
	{
		Say(std::string("TEAMSTATE ") + why + ": exception reading GameState team fields");
		return;
	}
	char buf[256];
	snprintf(buf, sizeof(buf),
		"TEAMSTATE %s: CurrentTeamMode=%u(0=Invalid,1=Solo,2=Duo,3=Trio,4=Quad) TeamsInMatch.count=%d",
		why, gsf.teamMode, gsf.teamsCount);
	Say(buf);
	for (int i = 0; i < gsf.teamsFilled; ++i)
	{
		const auto& t = gsf.teams[i];
		snprintf(buf, sizeof(buf),
			"TEAMSTATE   team[%d] guid=%08X-%08X-%08X-%08X teammates=%d",
			i, t.guid[0], t.guid[1], t.guid[2], t.guid[3], t.mateCount);
		Say(buf);
	}

	// GameState::PlayerArray (Engine_Classes.h, standard AGameStateBase field)
	// lists every player in the match, local and remote - unlike
	// AIGPlayerState, whose StaticClass() isn't linked into this DLL
	// (IGActorSystem_Package.cpp isn't a compiled source here), so raw
	// APlayerState* + byte offsets is used instead of a typed lookup.
	const int32_t psCount = gs->PlayerArray.Count();
	const int32_t psLimit = psCount < 8 ? psCount : 8;
	for (int32_t i = 0; i < psLimit; ++i)
	{
		APlayerState* ps = gs->PlayerArray[i];
		if (!ps) continue;
		PsTeamFields psf = ReadPsTeamFieldsLeaf(ps);
		if (!psf.ok) continue;
		// HUD inputs: EOSLobbyStatus @PS+0xA21, AllTeammatesID TArray @PS+0xA28
		// (count at +8), bShowTeammateInfo @PS+0xA50. These are what the native
		// teammate HUD binds to - all zeros means the DS never wrote them (or
		// replication never delivered them).
		const uint8_t* pb = reinterpret_cast<const uint8_t*>(ps);
		const int eosStatus = pb[0x0A21];
		const int matesCount = *reinterpret_cast<const int32_t*>(pb + 0x0A28 + 8);
		const int showInfo = pb[0x0A50];
		// PlayerNamePrivate @PS+0x300 - what the world nameplate and HUD rows
		// resolve. Dumped so a working Duos run shows the reference value vs
		// the machine-name fallback seen in Playground.
		const auto* pnf = reinterpret_cast<const CG::FString*>(pb + 0x0300);
		char pname[64] = {};
		if (pnf->Data() && pnf->Count() > 0)
		{
			int ci = 0;
			for (int32_t w = 0; w < pnf->Count() && ci < 60; ++w)
			{ wchar_t c = pnf->Data()[w]; pname[ci++] = (c < 128 && c > 31) ? (char)c : '?'; }
		}
		snprintf(buf, sizeof(buf),
			"TEAMSTATE   PS[%d]=%p TeamID=%08X-%08X-%08X-%08X leader=%d partyMemberId=%d eos=%d mates=%d showInfo=%d name='%s'",
			i, static_cast<void*>(ps), psf.teamId[0], psf.teamId[1], psf.teamId[2], psf.teamId[3],
			psf.leader ? 1 : 0, psf.partyMemberId, eosStatus, matesCount, showInfo, pname);
		Say(buf);
	}

	// Local PC's bMakeTeammatesVisible (+0xCA6) - the RepNotify that flips the
	// HUD into teammate mode on the owning client.
	if (UGameplayStatics* gs2 = UObject::FindObject<UGameplayStatics>())
		if (UWorld* world = UWorld::GWorld[0])
			if (APlayerController* pc = gs2->GetPlayerController(world, 0))
			{
				const int mtv = reinterpret_cast<const uint8_t*>(pc)[0x0CA6];
				snprintf(buf, sizeof(buf), "TEAMSTATE   local PC=%p bMakeTeammatesVisible=%d",
					static_cast<void*>(pc), mtv);
				Say(buf);
			}
}

// ---------------------------------------------------------------------------
// Game-thread pump. UObject access must happen on the game thread â€” the first
// off-thread ProcessEvent (HasPlayerDataDownloadedAtLeastOnce) blocked the
// worker permanently. exe+0x30A6A50 is the same per-tick dispatcher the full
// client's LoadingHookDetour and the server mod's bot logic drive off.
// ---------------------------------------------------------------------------
typedef void(__thiscall* LoadingHookFn)(void*, void*);
static LoadingHookFn g_OrigLoadingHook = nullptr;

static bool ReplayViewerMode();   // defined with the replay code below

static void TickNativeSession(const ULONGLONG now)
{
	// A REPLAY WINDOW IS NOT A SESSION. It is a second copy of the game the launcher opened just to
	// watch a recording, so it signs in to nothing: no guest auth, no party, no friends, no presence.
	// Without this it logged in as the player a SECOND time and even made itself a party - while
	// their own game, the one that is actually them, was signed in next to it. The recording itself
	// needs none of it: the one-time pass it was started with is all the backend asks for.
	if (ReplayViewerMode()) return;
	const std::wstring& guestName = ResolvedGuestName();
	static bool callbacksReady = false, friendsReady = false;
	static ULONGLONG nextAuth = 0, nextPoll = 0, nextDiagnostic = 0;
	if (now < nextPoll) return;
	nextPoll = now + 2000;
	if (!callbacksReady)
	{
		const int cb = EnsureNativePartyCallbacks();
		callbacksReady = cb == 1 || cb == 2;
		if (!callbacksReady) return;
		RVLog::Line("PARTY", "Native party callbacks ready before authentication");
	}
	if (!friendsReady)
	{
		const int fb = EnsureNativeFriendsCallbacks();
		friendsReady = fb == 1 || fb == 2;
		if (friendsReady)
			RVLog::Line("FRIENDS", "Native friends callbacks ready (registrar exe+0xC3BFA0)");
	}

	// Main loop: retry guest auth until accepted, then poll for the cozmo_id
	// and publish party attributes once the manager exists.
	static int attempts = 0;
	if (!g_GuestAuthDone.load())
	{
		// native getter returns '' forever with the backend - the commit is
		// the only local-id source; attribute publish carries member names.
		TryCommitCozmoId();
		if (s_LocalCozmoIdReady.load())
		{
			g_GuestAuthDone.store(true);
			EnsureFriendsFetchStarted();
			RVLog::Line("AUTH", "Guest account ready on game thread");
		}
		else
		{
			// The launcher just (re)connected and linked this PC: retry now and
			// go back to the fast cadence.
			if (g_RvAuthRetryNow.exchange(false))
			{
				nextAuth = now;
				attempts = 0;
				RVLog::Line("AUTH", "Launcher reconnected - retrying the game login now");
			}
			if (now >= nextAuth)
			{
				const bool accepted = TryGuestAuth(guestName);
				++attempts;
				nextAuth = now + (attempts <= 3 ? 10000 : 60000);
				RVLog::Line("AUTH", std::string("Guest request accepted=") +
					(accepted ? "true" : "false") + " attempt=" + std::to_string(attempts));
				// Still not signed in after the first try: find out why.
				if (attempts >= 2) CheckBackendLoginAsync();
			}
		}
	}
	if (!g_GuestAuthDone.load()) return;
	TryPublishPartyAttributes(guestName);
	TryArmInviteEvents();
	TryConsumeStuckInvite();
	TryRebindStaleParty();
	if (now >= nextDiagnostic)
	{
		nextDiagnostic = now + 10000;
		ProbeNativeCozmoId();
		DumpPartyState("periodic");
		DumpNativeTeamState("periodic");
	}
}

// Rebind watchdog: after leave/kick the backend reseats us into a fresh solo
// party server-side, but cozmo.dll only binds a party through a create/join
// ack - a pushed leader_changed naming a party it never acked is ignored,
// leaving InParty=1 with an empty LeaderID ("waiting on party leader") or
// InParty=0 until the next reconnect. Re-issuing the native CreateParty
// export hits the backend's idempotent create_party handler, which returns
// our CURRENT membership (the reseated solo party) and re-pushes
// leader_changed - rebinding without a client refresh.
static void __cdecl PartyRebindNoop(void*, const void*) {}

// exe+0x132E310: SetReadyToHandleInviteEvents(pm, flag) - writes pm+0xaaa and,
// when flipping true while pm+0xaa9 (pending invite status) is set, tail-calls
// ConsumePendingInvites (0x1303BF0) so a queued invite displays immediately.
// Retail arms it from a delegate thunk (FUN_1413DAE00) that only fires on a
// specific login/party event - when it never runs, +0xaaa stays 0 and:
//   - InviteToCozmoParty_Internal early-returns ("not ready to handle invite
//     events") so OUTGOING invites silently die, and
//   - OnInvitedToCozmoParty routes to the dead EOS path instead of
//     ConsumePendingInvites, so INCOMING invites never reach the UI.
// That is the "must be in a party once before invites work" asymmetry - the
// first real membership is what reliably fires the delegate. Arm it ourselves
// as soon as the party manager is live.
using FnSetInviteReady = void(__fastcall*)(void* pm, char flag);
static int SetInviteReadyLeaf(uint8_t* pm)
{
	__try
	{
		if (pm[0xAAA]) return 0; // already armed
		auto fn = reinterpret_cast<FnSetInviteReady>(
			reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + 0x132E310);
		fn(pm, 1);
		return 1;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
	return -1;
}
static void TryArmInviteEvents()
{
	USheikPartyManager* pm = FindLiveObject<USheikPartyManager>();
	if (!pm) return;
	const int r = SetInviteReadyLeaf(reinterpret_cast<uint8_t*>(pm));
	if (r == 1) Say("invite events: armed ready-to-handle flag (pm+0xaaa)");
	else if (r < 0) Say("invite events: arm FAULTED");
}

// exe+0x1303BF0: ConsumePendingInvites(pm) - dispatches on +0xaa9
// (1=join, 2=eos path, 3=received-cozmo-invite -> broadcast +0x2c8 +
// inviter account query). Any intake path that writes the pending triple
// (+0x978/0x988/0x998) without setting +0xaa9 leaves the invite recorded
// but never dispatched - no query, no broadcast, no prompt. Watch for that
// stuck state and force the dispatch natively.
using FnConsumePending = void(__fastcall*)(void* pm);
static int ConsumeStuckInviteLeaf(uint8_t* pm, char* statusOut)
{
	__try
	{
		struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
		auto* inv = reinterpret_cast<FSL*>(pm + 0x978);
		*statusOut = pm[0xAA9];
		if (!inv->Data || inv->Count <= 1) return 0;   // nothing pending
		if (*statusOut != 0) return 0;                  // already dispatched
		pm[0xAA9] = 3;                                  // received-cozmo-invite
		reinterpret_cast<FnConsumePending>(
			reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + 0x1303BF0)(pm);
		return 1;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
	return -1;
}
static void TryConsumeStuckInvite()
{
	static ULONGLONG s_SeenAt = 0;
	static wchar_t s_LastFired[96] = {};
	static ULONGLONG s_LastFiredAt = 0;
	USheikPartyManager* pm = FindLiveObject<USheikPartyManager>();
	if (!pm) { s_SeenAt = 0; return; }
	uint8_t* base = reinterpret_cast<uint8_t*>(pm);
	// Debounce: the intake writes +0x978 a frame or two before +0xaa9 - only
	// force-dispatch once the state has persisted across two polls.
	struct FSL { wchar_t* Data; int32_t Count; int32_t Max; };
	auto* inv = reinterpret_cast<FSL*>(base + 0x978);
	const bool stuck = inv->Data && inv->Count > 1 && base[0xAA9] == 0;
	if (!stuck) { s_SeenAt = 0; return; }
	const ULONGLONG now = GetTickCount64();
	// Same inviter fired recently = decline/revoke leftover, not a new invite.
	if (s_LastFired[0] && now - s_LastFiredAt < 30000 &&
		inv->Count - 1 == (int)wcslen(s_LastFired) &&
		memcmp(inv->Data, s_LastFired, wcslen(s_LastFired) * 2) == 0)
		return;
	if (!s_SeenAt) { s_SeenAt = now; return; }
	if (now - s_SeenAt < 1500) return;
	s_SeenAt = 0;
	char status = 0;
	const int r = ConsumeStuckInviteLeaf(base, &status);
	if (r == 1)
	{
		int c = inv->Count - 1; if (c > 95) c = 95;
		memcpy(s_LastFired, inv->Data, c * 2); s_LastFired[c] = 0;
		s_LastFiredAt = now;
		Say("invite events: pending invite stuck (status=0) - force-dispatched ConsumePendingInvites");
	}
	else if (r < 0) Say("invite events: stuck-invite dispatch FAULTED");
}
static int PartyRebindLeaf()
{
	__try
	{
		static uint8_t errBuf[0x100] = {};
		return g_OrigCozmoCreateParty(4u, (void*)&PartyRebindNoop,
			nullptr, errBuf) ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
// pm can hold no bound party while cozmo.dll reports membership - the
// startup Task_CreateParty raced the socket ("Not connected"), the backend
// reseated membership anyway, and every later create is rejected client-side
// with "Already in an active party". The manager only binds its group state
// (pm+0x9d8) through a task completion, so the raw CreateParty rebind can't
// help and invites fail "No active party for Cozmo invites". Fix: leave to
// clear the stale membership, then create through the native task layer
// (TestCreateParty queues Task_CreateParty, whose completion binds the pm).
static int CreatePrivatePartyCallLeaf(USheikPartyManager* pm, UFunction* fn)
{
	__try { g_OrigProcessEvent(pm, fn, nullptr); return 1; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
}
static int CreatePrivatePartyLeaf(USheikPartyManager* pm)
{
	if (!g_OrigProcessEvent) return -3;
	UFunction* fn = UObject::FindObject<UFunction>(
		"Function Sheik.SheikPartyManager.CreatePrivateParty");
	return fn ? CreatePrivatePartyCallLeaf(pm, fn) : -1;
}
static int PmHasCozmoParty(USheikPartyManager* pm)
{
	if (!pm || !g_OrigProcessEvent) return -1;
	UFunction* fn = UObject::FindObject<UFunction>(
		"Function Sheik.SheikPartyManager.HasCozmoParty");
	return fn ? CallPartyBool(pm, fn) : -1;
}
// The "waiting for party leader" lock: the member left (or was kicked / the
// party disbanded) but the pm still holds a bound party - either cozmo.dll
// kept the membership with no leader (lid empty), or the backend already
// dropped us (inV==0) while pm+0x9d8 never unbound. PartyRebindLeaf can't
// fix either: a raw CreateParty is rejected "Already in an active party"
// while a membership exists, and it never rebinds pm anyway. Only the
// task-layer LeaveParty tears down both sides together; after it completes
// the inV==0 && pmBound==0 branch below re-seats a solo party.
static int NativeLeavePartyCallLeaf(USheikPartyManager* pm, UFunction* fn)
{
	struct { uint8_t bLeaveCozmoParty, bLeaveTeamParty; } p{ 1, 1 };
	__try { g_OrigProcessEvent(pm, fn, &p); return 1; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
}
static int NativeLeavePartyLeaf(USheikPartyManager* pm)
{
	if (!g_OrigProcessEvent) return -3;
	UFunction* fn = UObject::FindObject<UFunction>(
		"Function Sheik.SheikPartyManager.LeaveParty");
	return fn ? NativeLeavePartyCallLeaf(pm, fn) : -1;
}
static void TryRebindStaleParty()
{
	static ULONGLONG s_StaleSince = 0;
	static ULONGLONG s_Next = 0;
	const ULONGLONG now = GetTickCount64();
	// Fast: a member just left or was kicked (party-drive) - every 0.3 s, no debounce, no cooldown.
	const bool fast = now < g_PartyFastUntil.load();
	if (now < s_Next) return;
	s_Next = now + (fast ? 300 : 5000);
	if (!g_OrigCozmoCreateParty ||
		!s_LocalCozmoIdReady.load(std::memory_order_acquire)) return;
	int inV = -1, ldV = -1;
	wchar_t pid[64] = {}, lid[64] = {};
	if (ProbeCozmoDll(&inV, &ldV, pid, 64, lid, 64) <= 0) return;
	USheikPartyManager* pmObj = FindLiveObject<USheikPartyManager>();
	const int pmBound = pmObj ? PmHasCozmoParty(pmObj) : -1;
	const bool unboundMember = (inV == 1 && pmBound == 0);
	const bool stale = (inV == 1 && lid[0] == L'\0') || inV == 0 || unboundMember;
	if (!stale)
	{
		s_StaleSince = 0;
		// Leading a party of our own again after the kick/leave: the Play button hears it now, not in 10 s.
		if (fast && inV == 1 && ldV == 1 && pmBound == 1)
		{
			g_PartyFastUntil = 0;
			NotifyLeaderOrSolo();
		}
		return;
	}
	if (s_StaleSince == 0) { s_StaleSince = now; return; }
	// Debounce join/leave transitions: 8 s normally; 1.5 s right after a kick/leave - longer than the
	// moment a player is party-less while joining someone else's party, so this never races a join.
	if (now - s_StaleSince < (fast ? 1500ull : 8000ull)) return;
	// Searching, or just matched (the backend's party for this match is here): leaving or creating a party
	// now would change the party we join the server with. Wait until that's over.
	{
		USheikMatchmakingCallbacks* mmLive = FindLiveObject<USheikMatchmakingCallbacks>();
		if ((mmLive && mmLive->bIsInMatchmaking) || BackendPartyFresh())
		{
			static ULONGLONG s_HeldLogged = 0;
			if (now - s_HeldLogged > 30000) { s_HeldLogged = now; Say("party-rebind: held off - match ticket live"); }
			s_StaleSince = 0;
			return;
		}
	}
	s_StaleSince = 0;
	s_Next = now + (fast ? 300 : 15000); // cooldown between rebind attempts (none right after a kick/leave)
	if (unboundMember)
	{
		// Clear the stale cozmo membership so a task-layer create can run;
		// next cycle hits the inV==0 && unbound branch below.
		Say("party-rebind: cozmo membership but pm unbound - leaving to rebind");
		ResolveCozmoPartyFns();
		const bool left = CozmoLeaveCurrentPartyLeaf();
		Say(std::string("party-rebind: leave ret=") + (left ? "1" : "0"));
		return;
	}
	if (pmObj && pmBound == 1 &&
		(inV == 0 || (inV == 1 && lid[0] == L'\0')))
	{
		// pm bound to a party that's gone (or leaderless) on the backend.
		// Native leave unbinds pm and clears any leftover cozmo membership;
		// next cycle the pmBound==0 branch re-seats a solo party.
		Say("party-rebind: dead party binding (InParty=" + std::to_string(inV) +
			") - native LeaveParty(true,true)");
		const int r = NativeLeavePartyLeaf(pmObj);
		Say("party-rebind: LeaveParty ret=" + std::to_string(r));
		return;
	}
	if (inV == 0 && pmBound == 0 && pmObj)
	{
		Say("party-rebind: no party, pm unbound - native CreatePrivateParty");
		const int r = CreatePrivatePartyLeaf(pmObj);
		Say("party-rebind: CreatePrivateParty ret=" + std::to_string(r));
		return;
	}
	Say("party-rebind: stale party (InParty=" + std::to_string(inV) +
		" IsLeader=" + std::to_string(ldV) + ") - re-issuing CreateParty");
	const int r = PartyRebindLeaf();
	Say("party-rebind: CreateParty ret=" + std::to_string(r));
}

// POD-only: reads the world/GameState pointers under SEH (teardown leaves
// them stale mid-transition).
static bool MatchWorldLeaf()
{
	__try
	{
		UWorld* w = UWorld::GWorld[0];
		return w && w->GameState;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
	return false;
}

// First live (non-CDO) instance of the blueprint class that owns fn.
static UObject* FindLiveOwnerOf(UFunction* fn)
{
	if (!fn || !fn->Outer) return nullptr;
	for (int32_t i = 0; i < UObject::GetGlobalObjects().Count(); ++i)
	{
		UObject* o = UObject::GetGlobalObjects().GetByIndex(i);
		if (o && o->Class == static_cast<UClass*>(fn->Outer) &&
			o->GetName().find("Default__") == std::string::npos)
			return o;
	}
	return nullptr;
}

// s_ForcePartyRedrive is consumed by TickPartyLobbyActorsInner to re-run the
// full lobby actor/widget drive on the new frontend map after a match return.
// F on the round-over EOM screen = Play Again (the game only binds F while the round
// is still running). Only for this client's own focused window - two testers can
// share one desktop.
static void MaybePollPlayAgainKey()
{
	static bool s_WasDown = false;
	const bool down = (GetAsyncKeyState('F') & 0x8000) != 0;
	const bool edge = down && !s_WasDown;
	s_WasDown = down;
	if (!edge || !s_EomRoundOver || !s_EomShownThisMatch || !IsBRMatchNow(s_EomConfig)) return;
	DWORD pid = 0;
	GetWindowThreadProcessId(GetForegroundWindow(), &pid);
	if (pid != GetCurrentProcessId()) return;
	StartPlayAgain("F", nullptr);
}

static void MaybeRedriveLobbyActors(ULONGLONG now)
{
	if (!s_LobbyActorsAt || now < s_LobbyActorsAt) return;
	s_LobbyActorsAt = 0;
	s_ForcePartyRedrive = true;
	Say("match-return: forcing lobby party-actor re-drive");
}

// Duos-style teammate HUD in Playground: natively the container builds only
// the name+mic roster bar (WBP_Sheik_TeammateInfo_Playground via
// SetupPlaygroundPartyUI) and never runs UpdateTeammateHUDInfo - the call
// that builds WBP_Sheik_TeammateInfo rows (name + health bar) from the
// replicated team. When the DS has teamed our party, seed the container's
// controller/playerstate fields (+0x430/+0x438) and drive it ourselves.
// Playground HUD swap: hide WBP_Sheik_TeammateInfo_Playground (done via
// ShouldCollapseSoloPartyBadge -> Collapsed, both sweep + ProcessEvent paths)
// and drive the container's full teammate path instead: seed its
// SheikPlayerController/CurrentPlayerState fields, run UpdateTeammateHUDInfo
// (builds WBP_Sheik_TeammateInfo rows with health bars), then force the
// container and its bound row widget Visible - native Playground init may
// have left them collapsed when it chose the roster-bar variant.
static void DumpContainerScriptsLeaf(UObject* c)
{
	__try
	{
		static const char* names[] = {
			"UpdateTeammateHUDInfo", "SetupPlaygroundPartyUI",
			"HandleonTeamInfoUpdated", "ConstructOnlyOnce",
			"ClearNonTeammateInfo", "ClearList",
			"ExecuteUbergraph_WBP_Sheik_TeammateInfoContainer" };
		for (const char* n : names)
			if (UFunction* f = FindClassFunction(c, n))
				DumpFunctionScript(f);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

struct TIHudSnapshot
{
	uintptr_t vbox, tinfo;
	int cVis, tVis, vboxKids, numW, gotPawn;
};
static void DriveTeammateContainerLeaf(UObject* c, void* pc, void* ps,
	UFunction* setVis, TIHudSnapshot* s)
{
	__try
	{
		uint8_t* b = reinterpret_cast<uint8_t*>(c);
		if (pc) *reinterpret_cast<void**>(b + 0x430) = pc;
		if (ps) *reinterpret_cast<void**>(b + 0x438) = ps;
		CallZeroParam(c, "UpdateTeammateHUDInfo");
		// Force the container + its bound full-row widget Visible.
		if (setVis && b[0xC3] != 0)
		{
			struct { uint8_t InVisibility; } p{ 0 };
			GuardedProcessEvent(c, setVis, &p);
		}
		UObject* tinfo = *reinterpret_cast<UObject**>(b + 0x428);
		if (tinfo && setVis &&
			reinterpret_cast<const uint8_t*>(tinfo)[0xC3] != 0)
		{
			struct { uint8_t InVisibility; } p{ 0 };
			GuardedProcessEvent(tinfo, setVis, &p);
		}
		// Post-state snapshot (read inside the leaf, logged by the caller).
		s->vbox  = *reinterpret_cast<const uintptr_t*>(b + 0x420);
		s->tinfo = *reinterpret_cast<const uintptr_t*>(b + 0x428);
		s->cVis  = b[0xC3];
		s->tVis  = s->tinfo ? *reinterpret_cast<const uint8_t*>(s->tinfo + 0xC3) : -1;
		s->vboxKids = s->vbox ? *reinterpret_cast<const int32_t*>(s->vbox + 0x110) : -1;
		s->numW  = *reinterpret_cast<const int32_t*>(b + 0x444);
		s->gotPawn = b[0x440];
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Raw class-pointer check + CDO/archetype flag filter, guarded - the object
// array can hold half-freed widgets during map transitions. 0x10 =
// RF_ClassDefaultObject, 0x20 = RF_ArchetypeObject.
static bool IsTeammateContainerLeaf(UObject* c, const UClass* cls)
{
	__try
	{
		// 0x30 = CDO/archetype; 0x8000 = RF_BeginDestroyed, 0x10000 = RF_FinishDestroyed -
		// never write into a widget that is already being torn down.
		return c && c->Class == cls && !(c->Flags & (0x30 | 0x8000 | 0x10000));
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
	return false;
}

// GC crash guard (exe+0x172D671, full dump 2026-09-28): the collector crashed reading
// WBP_Sheik_TeammateInfoContainer.CurrentPlayerState (+0x438) - a PlayerState that had
// already been freed. It happened in the teardown after the game server went away
// (net timeout), in any mode; the native widget sets that field itself. So: the moment
// the connection is lost / we travel, clear the container's controller + player-state
// links (+0x430/+0x438) - the HUD is leaving with the map anyway - and every 2 s drop
// any link that no longer points at a live object.
static UClass* TeammateContainerClass()
{
	static UClass* s_Cls = nullptr;
	static ULONGLONG s_NextTry = 0;
	// Not loaded yet (menu, before the first match HUD): look again at most every 10 s, not on every
	// call - each try walks the whole object list.
	if (!s_Cls && GetTickCount64() >= s_NextTry)
	{
		s_NextTry = GetTickCount64() + 10000;
		for (UObject* o : UObject::FindObjects<UObject>())
			if (o && o->GetName() == "WBP_Sheik_TeammateInfoContainer_C" &&
			    o->IsA(UClass::StaticClass()))
			{ s_Cls = static_cast<UClass*>(o); break; }
	}
	return s_Cls;
}

// Still a live UObject: its InternalIndex (+0xC) names a GObjects slot that holds this
// very pointer and is not marked unreachable. Freed/reused memory fails this.
static bool IsLiveUObjectPtr(const void* p)
{
	__try
	{
		if (!p || !UObject::GObjects) return false;
		const int32_t idx = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(p) + 0xC);
		if (!UObject::GObjects->IsValidIndex(idx)) return false;
		const FUObjectItem* it = UObject::GObjects->GetItemByIndex(idx);
		return it && it->Object == p && !it->IsUnreachable();
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
	return false;
}

// all=true clears both links; otherwise only links to objects that are gone.
static int ClearTeammateContainerLinksLeaf(UObject* c, bool all)
{
	__try
	{
		uint8_t* b = reinterpret_cast<uint8_t*>(c);
		static const int kOffs[2] = { 0x430, 0x438 };
		int n = 0;
		for (int i = 0; i < 2; ++i)
		{
			void** ref = reinterpret_cast<void**>(b + kOffs[i]);
			if (*ref && (all || !IsLiveUObjectPtr(*ref))) { *ref = nullptr; ++n; }
		}
		return n;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
	return -1;
}

static void ClearTeammateHudLinks(const char* why, bool all)
{
	UClass* cls = TeammateContainerClass();
	if (!cls) return;
	// The containers (a handful) are remembered and the object list is walked again at most every 10 s
	// (or on a teardown, all=true) - by index, without copying it: the old version built a list of every
	// object (2M+ in a match) every 2 s on the game thread, a regular stutter for everyone.
	static std::vector<UObject*> s_Containers;
	static ULONGLONG s_NextScan = 0;
	const ULONGLONG now = GetTickCount64();
	if (all || now >= s_NextScan)
	{
		s_NextScan = now + 10000;
		s_Containers.clear();
		const int32_t count = SpecObjectCount();
		for (int32_t i = 0; i < count; i++)
			if (UObject* o = SpecObjectAtLeaf(i, cls)) s_Containers.push_back(o);
	}
	int containers = 0, cleared = 0;
	for (UObject* c : s_Containers)
	{
		if (!IsLiveUObjectPtr(c) || !IsTeammateContainerLeaf(c, cls)) continue;
		++containers;
		const int n = ClearTeammateContainerLinksLeaf(c, all);
		if (n > 0) cleared += n;
	}
	if (cleared > 0)
		Say(std::string("HUDGUARD ") + why + ": cleared " + std::to_string(cleared) +
			" teammate-HUD link(s) in " + std::to_string(containers) + " container(s)");
}

// ---------------------------------------------------------------------------
// Invisible players (2026-10-09): another player stays invisible on THIS client while their teammates
// see them. Their outfit (FSheikSpawnParams) replicates on their PLAYER STATE (+0x528); the character's
// body (USheikSkeletalMeshComponent) merges its meshes from it when the character arrives. If the
// character reaches this client before that outfit, the merge runs with nothing and nothing redoes it -
// a client-side ordering race (clients that got them the other way round are fine).
// Every 1 s in a match: a character whose player state has an outfit but whose body never merged one
// for 3 s gets ASheikCharacter::ReloadCharacter(outfit) - the call the Locker Room uses. Max 3 tries per
// character, each crash-guarded and logged [REDRESS]. "Never merged" = no skeletal mesh, or (only when
// our own dressed body proves the field is filled) merged from an outfit with no meshes.
// The reload always uses the MOST COMPLETE outfit the player has: the one their body already merged
// (CurrentSpawnParams) when it has more pieces than the player state's copy, else the player state's -
// never fewer pieces than they already wear (a late / thinner player-state copy made dressed players bare).
// ---------------------------------------------------------------------------
// 2026-11-01 (PLAYER_INVISIBLE_TO_SOME_VIEWERS.md, stages 1 + 2): the repair no longer gives up for good and says
// what it saw. Per character: three quick tries, then one every 30 s up to kRedressMaxTries; the count starts again
// when the inputs change (a new or longer outfit on the player state, or the body merging something else). A
// remote character whose player state has NO outfit for 10 s is logged as "outfit never arrived" - a different
// failure (server / ordering), which a reload cannot fix. The "merged from an empty outfit" test is trusted once
// ANY character in this world (ours or another) shows a filled merge field, so spectators get it too. Every
// [REDRESS] line goes to the log in its normal mode (RVLog::Always) - a bug report carries that file.
constexpr int kRedressQuickTries = 3, kRedressMaxTries = 10;
struct RedressState
{
	ULONGLONG bareSince = 0, nextTry = 0, noOutfitSince = 0;
	int tries = 0, total = 0;
	int lastPs = -1, lastBody = -1;     // the outfit sizes the last try used: a change means new inputs
	bool waitLogged = false, giveUpLogged = false;
};
static std::unordered_map<void*, RedressState> g_Redress;
struct RedressStats { int bare = 0, fixed = 0, stuck = 0, noOutfit = 0; };
static RedressStats g_RedressStats;

static void RedressLog(const std::string& msg) { RVLog::Always("PATCH", msg); }

static int MergedFromCountLeaf(APawn* pawn)
{
	__try
	{
		if (!pawn) return -1;
		UObject* mesh = *reinterpret_cast<UObject**>(reinterpret_cast<char*>(pawn) + 0x2A8);   // ACharacter::Mesh
		if (!mesh || !mesh->IsA(USheikSkeletalMeshComponent::StaticClass())) return -1;
		return *reinterpret_cast<int*>(reinterpret_cast<char*>(mesh) + 0xFA0 + 0x18);       // CurrentSpawnParams.MeshesToMerge.Num
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static APawn* LocalPawnLeaf(UWorld* world)
{
	__try
	{
		if (!world || !world->OwningGameInstance) return nullptr;
		auto& players = world->OwningGameInstance->LocalPlayers;
		if (players.Count() < 1 || !players[0] || !players[0]->PlayerController) return nullptr;
		return players[0]->PlayerController->Pawn;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// 1 = body never merged (needs a reload), 0 = fine, 2 = their player state has no outfit at all (yet),
// -1 = skip (not another player's character). psMeshes / bodyMeshes: pieces in the player state's outfit and in
// the outfit the body merged from; noSkeletal: the body has no mesh at all.
static int RedressCheckLeaf(APlayerState* ps, APawn* localPawn, bool useMergedFrom, ASheikCharacter** outChar,
	int* psMeshes, int* bodyMeshes, bool* noSkeletal)
{
	__try
	{
		*outChar = nullptr; *psMeshes = 0; *bodyMeshes = 0; *noSkeletal = false;
		if (!ps || !ps->IsA(ASheikPlayerStateCommon::StaticClass())) return -1;
		APawn* pawn = *reinterpret_cast<APawn**>(reinterpret_cast<char*>(ps) + 0x280);       // APlayerState::PawnPrivate
		if (!pawn || pawn == localPawn || !pawn->IsA(ASheikCharacter::StaticClass())) return -1;
		UObject* mesh = *reinterpret_cast<UObject**>(reinterpret_cast<char*>(pawn) + 0x2A8);
		if (!mesh || !mesh->IsA(USheikSkeletalMeshComponent::StaticClass())) return -1;
		char* m = reinterpret_cast<char*>(mesh);
		*outChar = reinterpret_cast<ASheikCharacter*>(pawn);
		*psMeshes = *reinterpret_cast<int*>(reinterpret_cast<char*>(ps) + 0x528 + 0x18);    // SpawnParams.MeshesToMerge.Num
		*bodyMeshes = *reinterpret_cast<int*>(m + 0xFA0 + 0x18);                             // CurrentSpawnParams.MeshesToMerge.Num
		*noSkeletal = *reinterpret_cast<void**>(m + 0x490) == nullptr;                       // USkinnedMeshComponent::SkeletalMesh
		if (*psMeshes <= 0) return *noSkeletal ? 2 : -1;   // no outfit to give them; only a body-less one matters
		const bool mergedEmpty = useMergedFrom && *bodyMeshes <= 0;
		return *noSkeletal || mergedEmpty ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// fromBody: re-merge the outfit the body already has (CurrentSpawnParams on its mesh), else the player state's.
static void ReloadWithOutfit(ASheikCharacter* ch, APlayerState* ps, bool fromBody)
{
	const char* src = fromBody
		? *reinterpret_cast<char**>(reinterpret_cast<char*>(ch) + 0x2A8) + 0xFA0     // ACharacter::Mesh -> CurrentSpawnParams
		: reinterpret_cast<char*>(ps) + 0x528;                                          // player state SpawnParams
	ch->ReloadCharacter(*reinterpret_cast<const FSheikSpawnParams*>(src));
}
static bool ReloadLeaf(ASheikCharacter* ch, APlayerState* ps, bool fromBody)
{
	__try { ReloadWithOutfit(ch, ps, fromBody); return true; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static int PlayerArrayLeaf(UWorld* w, APlayerState** out, int cap)
{
	__try
	{
		if (!w || !w->GameState) return 0;
		auto& arr = w->GameState->PlayerArray;
		int n = 0;
		for (int i = 0; i < arr.Count() && n < cap; ++i) if (arr[i]) out[n++] = arr[i];
		return n;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static std::string RedressWho(APlayerState* ps, ASheikCharacter* ch)
{
	char name[96];
	ReplayKoNameLeaf(ps, name, sizeof(name));
	return std::string("'") + (name[0] ? name : "?") + "' (" + std::to_string((uintptr_t)ch) + ")";
}

static void TickRemoteRedress(ULONGLONG now)
{
	static ULONGLONG s_Next = 0;
	if (now < s_Next) return;
	s_Next = now + 1000;
	UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;

	// A new world (match, travel, replay): forget every character, and report the last one's results.
	static UWorld* s_World = nullptr;
	static bool s_Trusted = false;
	if (w != s_World)
	{
		const RedressStats& r = g_RedressStats;
		if (s_World && (r.bare || r.noOutfit))
			RedressLog("[REDRESS] match summary: " + std::to_string(r.bare) + " player(s) with no body, " +
				std::to_string(r.fixed) + " fixed, " + std::to_string(r.stuck) + " never fixed, " +
				std::to_string(r.noOutfit) + " whose outfit never arrived");
		s_World = w;
		g_Redress.clear();
		g_RedressStats = {};
		s_Trusted = false;
	}

	APlayerState* list[128];
	const int n = PlayerArrayLeaf(w, list, 128);
	if (n <= 0) { g_Redress.clear(); return; }

	// The reload function; looked up again every 10 s while it is missing (a frontend world may not have it).
	static UFunction* s_Reload = nullptr;
	static ULONGLONG s_NextResolve = 0;
	if (!s_Reload && now >= s_NextResolve)
	{
		s_NextResolve = now + 10000;
		s_Reload = UObject::FindObject<UFunction>("Function Sheik.SheikCharacter.ReloadCharacter");
		static bool s_Said = false;
		if (s_Reload || !s_Said)
		{
			s_Said = true;
			RedressLog(std::string("[REDRESS] invisible-player fix ") + (s_Reload ? "on" : "waiting - ReloadCharacter not found yet"));
		}
	}

	APawn* local = LocalPawnLeaf(w);
	// The merged-outfit field is trusted once any body in this world shows it filled (ours, or another player's).
	if (!s_Trusted && MergedFromCountLeaf(local) > 0) s_Trusted = true;

	std::unordered_set<void*> seen;
	for (int i = 0; i < n; ++i)
	{
		ASheikCharacter* ch = nullptr;
		int psMeshes = 0, bodyMeshes = 0;
		bool noSkeletal = false;
		const int r = RedressCheckLeaf(list[i], local, s_Trusted, &ch, &psMeshes, &bodyMeshes, &noSkeletal);
		if (r < 0 || !ch) continue;
		if (bodyMeshes > 0) s_Trusted = true;
		seen.insert(ch);
		RedressState& st = g_Redress[ch];

		if (r == 2)
		{
			// No outfit on their player state and no body: a reload has nothing to use. Logged once.
			if (!st.noOutfitSince) st.noOutfitSince = now;
			if (!st.waitLogged && now - st.noOutfitSince >= 10000)
			{
				st.waitLogged = true;
				++g_RedressStats.noOutfit;
				RedressLog("[REDRESS] player " + RedressWho(list[i], ch) + " has no body and their outfit never arrived (10 s) - "
					"a server / ordering problem, nothing to reload");
			}
			continue;
		}
		st.noOutfitSince = 0;

		if (r == 0)
		{
			if (st.total)
			{
				++g_RedressStats.fixed;
				RedressLog("[REDRESS] player " + RedressWho(list[i], ch) + " visible now (after " + std::to_string(st.total) +
					" reload(s), " + std::to_string(st.bareSince ? (now - st.bareSince) / 1000 : 0) + " s)");
			}
			st = RedressState{};
			continue;
		}

		if (!st.bareSince)
		{
			st.bareSince = now;
			++g_RedressStats.bare;
			continue;
		}
		if (now - st.bareSince < 3000 || now < st.nextTry || !s_Reload) continue;

		// New inputs (the player state's outfit or the body changed since the last try): start counting again.
		if (st.total && (psMeshes != st.lastPs || bodyMeshes != st.lastBody) && st.tries >= kRedressQuickTries)
		{
			RedressLog("[REDRESS] player " + RedressWho(list[i], ch) + " got new outfit data (" + std::to_string(psMeshes) +
				" / " + std::to_string(bodyMeshes) + " pieces) - trying again");
			st.tries = 0;
			st.giveUpLogged = false;
		}
		if (st.total >= kRedressMaxTries)
		{
			if (!st.giveUpLogged)
			{
				st.giveUpLogged = true;
				++g_RedressStats.stuck;
				RedressLog("[REDRESS] player " + RedressWho(list[i], ch) + " still has no body after " + std::to_string(st.total) +
					" reloads (" + std::to_string((now - st.bareSince) / 1000) + " s) - FAILED, stopped trying");
			}
			continue;
		}

		// The most complete outfit they have - never fewer pieces than their body already merged.
		const bool fromBody = bodyMeshes > psMeshes;
		st.tries++;
		st.total++;
		st.lastPs = psMeshes;
		st.lastBody = bodyMeshes;
		st.nextTry = now + (st.tries < kRedressQuickTries ? 4000 : 30000);
		const bool ok = ReloadLeaf(ch, list[i], fromBody);
		RedressLog("[REDRESS] player " + RedressWho(list[i], ch) + " had no body for " + std::to_string((now - st.bareSince) / 1000) +
			" s (" + (noSkeletal ? "no mesh" : "merged an empty outfit") + ") - ReloadCharacter try " + std::to_string(st.total) +
			" with their " + (fromBody ? "own body's" : "profile") + " outfit (" + std::to_string(fromBody ? bodyMeshes : psMeshes) +
			" pieces)" + (ok ? "" : " FAULTED") + (s_Trusted ? "" : " (mesh check only)"));
	}
	for (auto it = g_Redress.begin(); it != g_Redress.end();) it = seen.count(it->first) ? std::next(it) : g_Redress.erase(it);
}

static void TickTeammateHudGuard(ULONGLONG now)
{
	static ULONGLONG s_Next = 0;
	if (now < s_Next) return;
	s_Next = now + 2000;
	ClearTeammateHudLinks("stale link", false);
}

// Diagnosis for launch-trail colours (-RVNativeDiagnostics=1 only): every player's
// trail showed the same "team" colour once each solo got a team of one. Dump the
// graphs that pick a player's party colour once they are loaded (in a match), so
// we can see what they test - PartyMemberID only, or team/party membership too.
static void DumpTrailColorScriptsOnce()
{
	if (!NativeDiagnosticsEnabled()) return;
	// The colour table GetTeamColorByID indexes (UGameInstance::PlayerTeamColors, +0x100):
	// its size says how many distinct trail colours a PartyMemberID can give.
	static bool s_TableLogged = false;
	if (!s_TableLogged)
	{
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (w && w->OwningGameInstance)
		{
			s_TableLogged = true;
			auto& cols = *reinterpret_cast<CG::TArray<FLinearColor>*>(
				reinterpret_cast<char*>(w->OwningGameInstance) + 0x100);
			std::string line = "TRAILCOLORS PlayerTeamColors count=" + std::to_string(cols.Count()) + ":";
			for (int i = 0; i < cols.Count() && i < 16; ++i)
			{
				char b[64];
				snprintf(b, sizeof(b), " [%d]=(%.2f,%.2f,%.2f)", i, cols[i].R, cols[i].G, cols[i].B);
				line += b;
			}
			Say(line);
		}
	}
	static ULONGLONG s_Next = 0;
	static int s_Found = 0;
	const ULONGLONG now = GetTickCount64();
	if (s_Found >= 4 || now < s_Next) return;
	s_Next = now + 5000;
	static const char* kNames[] = {
		"Function Char_VFXComponent.Char_VFXComponent_C.GetPartyMemberIDColor",
		"Function BPFL_SheikPartyMember.BPFL_SheikPartyMember_C.GetColorByPartyID",
		"Function Char_VFXComponent.Char_VFXComponent_C.ApplyTeamDecals",
		"Function Char_VFXComponent.Char_VFXComponent_C.OnTeamInfoUpdated" };
	static bool s_Done[4] = {};
	for (int i = 0; i < 4; ++i)
	{
		if (s_Done[i]) continue;
		if (UFunction* f = UObject::FindObject<UFunction>(kNames[i]))
		{
			s_Done[i] = true;
			s_Found++;
			DumpFunctionScript(f);
		}
	}
}

// Moderator spectate (admin panel "Spectate in game"): the camera rides the watched player's character,
// which on this machine only moves in network steps (the game smooths the mesh, not the body the camera
// arm hangs on) - a jerky view. While this game is a pure spectator, the watched character's camera arm
// gets camera lag (position + rotation), the engine's own smoothing. Only that character, only here.
static AActor* g_SpecSmoothedTarget = nullptr;
static bool ReplayActiveLeaf();                                     // defined with the replay code below
static void ReplayLeave();   // the game's own menu can trigger it, so ProcessEvent needs it early
static int SpecAdoptWatched(APlayerController* pc, AActor* want);   // defined with the spectator code below
static bool SmoothSpectatorCameraLeaf(APlayerController* pc)
{
	__try
	{
		// A replay viewer is not always flagged bOnlySpectator, and the camera should glide the same way.
		if (!pc || !pc->PlayerState || !pc->PlayerCameraManager
			|| (!pc->PlayerState->bOnlySpectator && !ReplayActiveLeaf())) { g_SpecSmoothedTarget = nullptr; return false; }
		AActor* t = pc->PlayerCameraManager->ViewTarget.Target;
		if (!t || t == g_SpecSmoothedTarget || (t == (AActor*)pc->Pawn && t != g_SpecBorrowed) || !t->IsA(ACharacter::StaticClass())) return false;
		g_SpecSmoothedTarget = t;
		UActorComponent* c = t->GetComponentByClass(USpringArmComponent::StaticClass());
		if (!c) return false;
		USpringArmComponent* arm = (USpringArmComponent*)c;
		arm->bEnableCameraLag = true;
		arm->bEnableCameraRotationLag = true;
		arm->CameraLagSpeed = 12.f;
		arm->CameraRotationLagSpeed = 10.f;
		arm->CameraLagMaxDistance = 400.f;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { g_SpecSmoothedTarget = nullptr; return false; }
}
static bool IsLiveObjectPtrClient(AActor* a)
{
	__try { return a && a->Class && !(a->Flags & 0x60000000); }   // RF_BeginDestroyed | RF_FinishDestroyed
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Next / previous player: Right / Left arrow while spectating (game window active) - the engine's own
// ServerViewNextPlayer / ServerViewPrevPlayer, answered by Server.dll for moderator spectators.
static void SpecKeysLeaf(int dir)
{
	__try
	{
		if (!g_SpecPc || !g_SpecPc->PlayerState || !g_SpecPc->PlayerState->bOnlySpectator) return;
		if (dir > 0) g_SpecPc->ServerViewNextPlayer(); else g_SpecPc->ServerViewPrevPlayer();
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}
static bool PatchExecuteConsoleCmd(const wchar_t* Cmd);   // defined further down

// ---- Review Replay: fetch a recorded match and play it ---------------------------------------
// The panel hands the game a one-time pass (rvclient://replay/<pass> -> the launcher -> here, in
// RVCLIENT_REPLAY_PASS or over the bridge). The game asks the backend what to play, downloads that
// match's recording into its own Saved\Demos and runs "demoplay". The pass is the whole credential:
// no path, no file name and no match id ever comes from this side.
// WHERE THEY WANT TO BE, not an order to go there now.
//
// "demoscrub" closes the demo connection and rebuilds the whole world from a checkpoint. Asking for
// another one while that is still happening is what crashed the replay whenever somebody dragged the
// timeline quickly: the engine is half way through putting a world together, and the second scrub
// pulls it out from under itself. (It is the same reason nothing of ours may read actors in that
// window.) So seeks COALESCE: the newest wanted position wins, and it is carried out once the last
// rebuild has had time to land. Dragging the timeline therefore costs one jump while you drag and
// one where you let go - never a pile of them.
static std::atomic<int> g_ReplaySeekWanted{ 0 };   // seconds they want to be at (0 = nothing wanted)
static ULONGLONG g_ReplaySeekReadyAt = 0;          // not before this: the last rebuild is still landing
static std::atomic<bool> g_ReplaySeeking{ false }; // a jump is in flight (the launcher greys the bar)
// A TIMER IS NOT A WORLD. The first version of this waited three seconds between scrubs, which was
// measured on one match and is simply wrong on another: a scrub that is still streaming its
// checkpoint in when the next one arrives tears the world out from under the engine, and the engine
// then reads the camera's dead view target - EXCEPTION_ACCESS_VIOLATION reading 0x114, no
// Client.dll frames, a second or two later. It is reproducible from the admin panel in one burst
// (scratchpad\probe_scrub_storm.mjs), because a browser can press far faster than a person with a
// keyboard. So a jump is not finished when a timer says so; it is finished when the world is back
// and the camera is on a player again, and until then no second scrub goes out.
static ULONGLONG g_ReplaySeekSettleFrom = 0;       // the scrub went out at this time
static std::atomic<bool> g_ReplaySeekSettling{ false };   // ... and has not landed yet
// AND THE WORLD HAS TO LOOK THE SAME TWICE.
//
// A scrub does not finish when the first characters appear. The demo stream goes on catching up for
// a second or two afterwards, spawning actors and throwing them away again, and the camera manager
// keeps whatever it was pointed at: attach to one of those and the engine reads it after it is gone
// (EXCEPTION_ACCESS_VIOLATION reading 0x114, inside the engine, no frames of ours). It survived one
// jump and died on the next - the jump was never the problem, the hurry afterwards was. So after a
// jump the camera waits until two scans a moment apart agree about how many bodies are in the world.
static int g_ReplayBodiesSeen = -1;
static ULONGLONG g_ReplayBodiesSince = 0;
// A JUMP IS TWO STEPS, A FRAME APART.
//
// Letting go of the watched character (UnPossess, the camera back on the controller, the HUD given
// back) and then destroying the whole world in the SAME frame leaves the engine's own follow-up
// work - input stack, widget bindings, the camera's copies of what it was looking at - half done
// against actors that no longer exist. The first jump of a session survived that; the second one
// did not, however long we waited in between. So the release happens on one tick and the scrub on
// the next, which is all the engine needed.
static int g_ReplayScrubTo = 0;                    // seconds, once the camera has been let go
static ULONGLONG g_ReplayScrubAt = 0;              // ... not before this tick
// ONE SCRUB PER PLAYBACK, AND NOT ONE MORE.
//
// The engine's SECOND demoscrub in a playback session kills this build. Measured, not guessed: a
// window that has jumped once dies on the next jump every single time - with the camera released
// first, with the watched character properly unpossessed, with the HUD borrow switched off
// entirely, and with fourteen seconds between the two. The first jump after playback starts is
// always fine (it is also how a replay opens on a reported moment).
//
// So a second jump does not scrub. It plays the recording again - the one world-rebuilding thing
// this build is happy to do repeatedly, because it is what opening a replay does - and then scrubs
// once, which is that session's first. A jump costs a few seconds more; it does not cost the replay.
static std::string g_ReplayDemoName;               // the local demo, kept so playback can restart
static int g_ReplayScrubsDone = 0;                 // scrubs issued since playback started
static std::atomic<int> g_ReplayRestartTo{ 0 };    // a restart is in flight, aiming at this second
static ULONGLONG g_ReplayRestartPlayAt = 0;        // ... and "demoplay" goes out at this time
// Test switch, developer only: -RVReplayNoHudBorrow plays a replay without taking the watched
// player's own HUD, which is how the crash above was pinned on the possession rather than on the
// scrub itself. Players never see it; the overlay HUD is used instead.
static bool ReplayNoHudBorrow()
{
	static int s_On = -1;
	if (s_On < 0) s_On = TestArg(L"-RVReplayNoHudBorrow") != nullptr ? 1 : 0;
	return s_On == 1;
}
// WHO THE CAMERA SHOULD BE ON, as a request rather than an act.
//
// The launcher and the admin panel can both ask for a player while the world is mid-rebuild - the
// panel especially, since it is a web page that knows nothing about the engine's state. Carrying
// such a request out where it arrives means walking the actor list of a half-built world, which is
// the same access violation as above. So every route in only records what is wanted, and the camera
// tick - the one place that knows the world is whole - does it.
static std::atomic<int> g_ReplayWantIndex{ -1 };   // put me on this slot (-1 = nothing asked)
static std::atomic<int> g_ReplayWantStep{ 0 };     // ... or this many places along the list
static std::atomic<bool> g_ReplayWantFreeCam{ false };   // ... or flip the free camera

// Three threads meet here: the bridge (pipe) thread brings a pass, a worker downloads the match,
// and the game thread starts playback and answers the keys. Everything they pass between them is
// written and read under this one lock, and each handoff is announced by its own flag - checking a
// std::string's own emptiness from another thread is reading a string somebody else is assigning,
// which is exactly the sort of once-in-a-hundred-runs crash nobody could ever place afterwards.
static SRWLOCK g_ReplayPassLock = SRWLOCK_INIT;
static std::atomic<bool> g_ReplayPassPending{ false };   // a pass is waiting to be fetched
static std::atomic<bool> g_ReplayReady{ false };         // the download is done, play it
static std::string g_ReplayPassWanted;        // set by the env/bridge, taken by the game thread
static std::string g_ReplayStartedName;       // the demo we told the engine to play
static int g_ReplaySeekMs = 0;                // where the report said to start (0 = the beginning)
// THIS GAME IS A REPLAY WINDOW. The launcher starts a second copy of the game just to watch a
// recording (-RVReplayWindow), so the player's own game - if they have one open - keeps running
// beside it, untouched: nobody has to leave a match to watch a report, and leaving the replay is
// simply closing this window. It is also the answer to a thing this build cannot do: a game cannot
// be brought back out of a demo world from the inside without crashing, and a window that exists
// only for the replay never has to be.
static bool ReplayViewerMode()
{
	static const bool s_On = wcsstr(GetCommandLineW(), L"-RVReplayWindow") != nullptr;
	return s_On;
}

static std::string g_ReplayPass;              // the pass this window was opened with (its session)
static SRWLOCK g_ReplayLiveLock = SRWLOCK_INIT;
static std::string g_ReplayLiveJson;          // what to tell the backend next (built on the game thread)
static std::atomic<bool> g_ReplayLiveRunning{ false };

static std::string g_ReplayMatchId;           // which match is playing (from the backend's manifest)
static std::string g_ReplayModeName;          // "Solos" - so a report from here names the match
static std::string g_ReplayRegion, g_ReplayServer;   // where it was played, for the panel ("Home", "Solos 1")
static long long g_ReplayPlayedAtMs = 0;      // when the match started (Unix ms, 0 = not known)
static void ReplayNoteDemoName(const std::string& name)   // the self-test's demoplay plan
{
	// -RVCMSelfTestWhere=<region>|<server> stands in for the backend's manifest (panel preview).
	std::string region, server;
	if (const wchar_t* w = TestArg(L"-RVCMSelfTestWhere="))
	{
		std::wstring v(w + wcslen(L"-RVCMSelfTestWhere="));
		if (!v.empty() && v[0] == L'"') v = v.substr(1, v.find(L'"', 1) - 1);
		else v = v.substr(0, v.find(L' '));
		for (wchar_t& c : v) if (c == L'_') c = L' ';
		const size_t bar = v.find(L'|');
		region.assign(v.begin(), bar == std::wstring::npos ? v.end() : v.begin() + bar);
		if (bar != std::wstring::npos) server.assign(v.begin() + bar + 1, v.end());
	}
	AcquireSRWLockExclusive(&g_ReplayPassLock);
	g_ReplayDemoName = name;
	g_ReplayRegion = region;
	g_ReplayServer = server;
	ReleaseSRWLockExclusive(&g_ReplayPassLock);
}
static std::atomic<bool> g_ReplayFetching{ false };
static ULONGLONG g_ReplayStartedAt = 0;       // when "demoplay" was issued (0 = not waiting on one)
static bool g_ReplayFreeCam = false;          // flying our own spectator pawn instead of watching a player
// Where the free camera is and where it is pointing. We move it ourselves rather than hoping the
// engine routes input to a replay's spectator pawn: a demo has no game mode, no input stack set up
// for a player, and no server to ask - so the one thing we can rely on is setting the pawn's
// location and the controller's rotation every frame, which is all the camera actually reads.
static FVector g_FreeCamPos{};
static FRotator g_FreeCamRot{};
static bool g_FreeCamSeeded = false;
static POINT g_FreeCamMouse{};
static bool g_FreeCamHaveMouse = false;
static ULONGLONG g_FreeCamLastTick = 0;
static std::string g_ReplayWatchWanted;       // the player the pass asked us to open on ("" = anybody)
static ULONGLONG g_ReplayWatchUntil = 0;      // ... and how long to keep trying while the world fills in
static bool g_ReplayViewerLogged = false;     // the one-off "what did the engine give us" line
static int g_ReplayLenMs = 0;                 // how long the match ran (from the backend's manifest)
static bool g_ReplayHudHidden = false;        // Hide HUD: draw none of our own overlay
// The launcher says where the picture is (owner 2026-10-30): inside its Watch page (false) - its own buttons are
// under it, so no overlay on the game - or in a window of its own / full screen (true) - our HUD then. Older
// launchers never say: the HUD shows.
static volatile bool g_ReplayOverlayWanted = true;
static bool g_ReplayCensusDone = false;       // the one-off "what is actually in this world" line
static bool g_ReplayUiCensusDone = false;     // ... and the one about the game's own spectator UI
static ULONGLONG g_ReplayKeyAt = 0;           // last time they pressed anything (the key list fades)
static std::atomic<bool> g_ReplayPanelUp{ false };   // the HUD is on screen (read on the UI thread)
// Who was in this match, straight from the backend's own record of it - a fixed list that exists
// before any actor does, so the order never shifts and a slot never changes meaning. Bots are not in
// it (they have no account); they are appended from the world as watchable-but-not-reportable.
struct ReplayParticipant
{
	std::string name;
	long long accountId = 0;
	int place = 0;
};
static std::vector<ReplayParticipant> g_ReplayParticipants;   // from the manifest, set once per replay

// One row of what can be watched right now: a participant (by slot) or a body with no participant.
struct ReplayRosterEntry
{
	std::string name;
	long long accountId = 0;
	int place = 0;
	bool bot = false;        // in the world but not in the match record - watchable, not reportable
	bool hasBody = false;
	AActor* pawn = nullptr;
	APlayerState* state = nullptr;
};
static std::vector<ReplayRosterEntry> g_ReplayRoster;

// Both defined further down: is a real match loaded (not the menu, not the startup map, not a match
// still loading), and is a replay playing right now?
static bool InMatchWorld();
static bool ReplayActiveLeaf();

// GET a path from the backend. Text into `out`, or straight to a file when `toFile` is set.
static bool HttpGetBackend(const std::wstring& path, std::string* out, const std::wstring& toFile)
{
	std::wstring host; INTERNET_PORT port = 0; bool secure = false;
	BackendHostPort(host, port, secure);
	if (out) out->clear();
	bool ok = false;
	HINTERNET hSession = WinHttpOpen(L"RVPatch/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
		WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!hSession) return false;
	HINTERNET hConn = WinHttpConnect(hSession, host.c_str(), port, 0);
	if (!hConn) { WinHttpCloseHandle(hSession); return false; }
	HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path.c_str(), nullptr,
		WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
	if (hReq)
	{
		if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
			WinHttpReceiveResponse(hReq, nullptr))
		{
			DWORD status = 0, len = sizeof(status);
			WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
				WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);
			if (status / 100 == 2)
			{
				HANDLE hf = INVALID_HANDLE_VALUE;
				if (!toFile.empty())
					hf = CreateFileW(toFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (toFile.empty() || hf != INVALID_HANDLE_VALUE)
				{
					ok = true;
					std::string chunk;
					DWORD dw = 0;
					while (WinHttpQueryDataAvailable(hReq, &dw) && dw)
					{
						chunk.resize(dw);
						DWORD rd = 0;
						if (!WinHttpReadData(hReq, &chunk[0], dw, &rd) || rd == 0) break;
						if (hf != INVALID_HANDLE_VALUE)
						{
							DWORD wrote = 0;
							if (!WriteFile(hf, chunk.data(), rd, &wrote, nullptr) || wrote != rd) { ok = false; break; }
						}
						else if (out) out->append(chunk.data(), rd);
					}
				}
				if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
			}
			else RVLog::Line("REPLAY", ("backend answered " + std::to_string(status) + " for the replay").c_str());
		}
		WinHttpCloseHandle(hReq);
	}
	WinHttpCloseHandle(hConn);
	WinHttpCloseHandle(hSession);
	return ok;
}

// The game's own Saved\Demos, asked of the engine rather than guessed - each instance can have its
// own user directory (-UserDir), so there is no one fixed path.
static bool SavedDirLeaf(wchar_t* out, size_t cap)
{
	out[0] = 0;
	__try
	{
		UKismetSystemLibrary* ksl = UObject::FindObject<UKismetSystemLibrary>();
		if (!ksl) return false;
		const wchar_t* w = ksl->GetProjectSavedDirectory().wc_str();
		if (!w || !*w) return false;
		wcsncpy_s(out, cap, w, _TRUNCATE);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; return false; }
}
static std::wstring DemosDirLeaf()
{
	wchar_t buf[600] = { 0 };
	if (!SavedDirLeaf(buf, 600) || !buf[0]) return L"";
	std::wstring dir(buf);
	if (dir.back() != L'/' && dir.back() != L'\\') dir += L'/';
	return dir + L"Demos/";
}

// Downloaded recordings are only for watching, never kept: a watched match used to stay in Saved\Demos
// for good (hundreds of MB per player), whatever their recording setting. Only our own downloads
// (rv-<match>.replay) are touched. keep = the file being played now, left alone.
static int SweepDownloadedReplays(const std::wstring& dir, const std::wstring& keep)
{
	if (dir.empty()) return 0;
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW((dir + L"rv-*.replay").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE) return 0;
	int removed = 0;
	do
	{
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
		if (!keep.empty() && _wcsicmp(fd.cFileName, keep.c_str()) == 0) continue;
		if (DeleteFileW((dir + fd.cFileName).c_str())) ++removed;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return removed;
}

static std::wstring g_ReplayDeletePath;            // the recording to remove once its playback is over
static ULONGLONG g_ReplayDeleteAt = 0;
static int g_ReplayDeleteTries = 0;

// Fetch on a worker thread (it is megabytes), then let the game thread start playback.
static void StartReplayFetch(const std::string& pass)
{
	if (pass.empty() || g_ReplayFetching.exchange(true)) return;
	std::thread([pass]() {
		const std::wstring wp(pass.begin(), pass.end());
		std::string info;
		if (!HttpGetBackend(L"/replay/" + wp, &info, L""))
		{
			RVLog::Line("REPLAY", "could not ask the backend what to play (link expired, or no backend)");
			g_ReplayFetching = false;
			return;
		}
		const std::string match = JsonStringValue(info, "match", 0);
		if (match.empty())
		{
			RVLog::Line("REPLAY", ("the backend refused that replay link: " + info.substr(0, 180)).c_str());
			g_ReplayFetching = false;
			return;
		}
		// Where the report said the incident was, so playback can start there instead of the drop.
		int seekMs = 0;
		const size_t at = info.find("\"atMs\":");
		if (at != std::string::npos) seekMs = atoi(info.c_str() + at + 7);

		// A STREAMED recording (backend replay-stream.js): nothing to download - the game plays it straight from
		// the backend with Unreal's HTTP replay streamer, asked for on this one playback. The launcher put the
		// backend's address in the game's Engine.ini ([HttpNetworkReplayStreaming] ServerURL). Older matches are
		// files and are downloaded as before.
		const std::string stream = JsonStringValue(info, "stream", 0);
		bool streamed = stream.size() == 32;
		for (char c : stream) if (!isxdigit((unsigned char)c)) streamed = false;
		std::string name;
		if (streamed)
		{
			name = stream + " ReplayStreamerOverride=HttpNetworkReplayStreaming";
			RVLog::Line("REPLAY", ("match " + match + " is streamed - playing it from the backend").c_str());
		}
		else
		{
			std::wstring dir;
			for (int i = 0; i < 100 && dir.empty(); i++) { dir = DemosDirLeaf(); if (dir.empty()) Sleep(100); }
			if (dir.empty())
			{
				RVLog::Line("REPLAY", "could not work out the game's Demos folder");
				g_ReplayFetching = false;
				return;
			}
			CreateDirectoryW(dir.c_str(), nullptr);
			if (const int old = SweepDownloadedReplays(dir, L""))
				RVLog::Line("REPLAY", ("removed " + std::to_string(old) + " recording(s) left from earlier viewing").c_str());
			name = "rv-" + match;
			const std::wstring file = dir + std::wstring(name.begin(), name.end()) + L".replay";
			if (!HttpGetBackend(L"/replay/" + wp + L"/file", nullptr, file))
			{
				RVLog::Line("REPLAY", "the replay file did not download");
				DeleteFileW(file.c_str());
				g_ReplayFetching = false;
				return;
			}
		}
		const std::string modeName = JsonStringValue(info, "modeName", 0);
		const std::string region = JsonStringValue(info, "region", 0), server = JsonStringValue(info, "server", 0);
		long long playedAt = 0;
		if (const size_t sa = info.find("\"startedAt\":"); sa != std::string::npos) playedAt = atoll(info.c_str() + sa + 12);
		// Who to open on. The panel sends the reported player when Review Replay comes from a report,
		// exactly as the live Spectate link does - so the moderator lands on them, not on player 1.
		const std::string watch = JsonStringValue(info, "watch", 0);
		// The match's own player list: name, account and placement, in the order the backend keeps it.
		std::vector<ReplayParticipant> roster;
		{
			const size_t arr = info.find("\"players\":[");
			size_t at = arr == std::string::npos ? std::string::npos : arr + 10;
			while (at != std::string::npos && at < info.size())
			{
				const size_t open = info.find('{', at);
				if (open == std::string::npos) break;
				const size_t close = info.find('}', open);
				if (close == std::string::npos) break;
				const std::string one = info.substr(open, close - open + 1);
				ReplayParticipant rp;
				rp.name = JsonStringValue(one, "name", 0);
				const size_t a = one.find("\"accountId\":");
				if (a != std::string::npos) rp.accountId = atoll(one.c_str() + a + 12);
				const size_t pl = one.find("\"placement\":");
				if (pl != std::string::npos) rp.place = atoi(one.c_str() + pl + 12);
				if (!rp.name.empty()) roster.push_back(rp);
				at = close + 1;
				if (info[at] == ']' || roster.size() > 100) break;
			}
		}
		// How long the match ran, so the timeline has an end as well as a position.
		int lenMs = 0;
		const size_t dur = info.find("\"durationMs\":");
		if (dur != std::string::npos) lenMs = atoi(info.c_str() + dur + 13);
		AcquireSRWLockExclusive(&g_ReplayPassLock);
		g_ReplayPass = pass;
		g_ReplaySeekMs = seekMs;
		g_ReplayMatchId = match;
		g_ReplayModeName = modeName;
		g_ReplayRegion = region;
		g_ReplayServer = server;
		g_ReplayPlayedAtMs = playedAt;
		g_ReplayWatchWanted = watch;
		g_ReplayParticipants = roster;
		g_ReplayLenMs = lenMs;
		g_ReplayStartedName = name;
		ReleaseSRWLockExclusive(&g_ReplayPassLock);
		g_ReplayReady = true;             // last, so the game thread only looks once it is all there
		RVLog::Line("REPLAY", ("match " + match + (streamed ? " - starting playback from the stream" : " downloaded - starting playback")).c_str());
		g_ReplayFetching = false;
	}).detach();
}

// Called from the bridge (pipe) thread when the panel opens a replay while the game is running.
// Asked by the launcher (bridge REPLAYSTOP). Parked for the game thread: this is the pipe thread,
// and leaving a replay tears the world down.
void PatchStopReplay()
{
	g_ReplayLeaveWanted = true;
}

void PatchQueueReplay(const std::string& pass)
{
	AcquireSRWLockExclusive(&g_ReplayPassLock);
	g_ReplayPassWanted = pass;
	ReleaseSRWLockExclusive(&g_ReplayPassLock);
	g_ReplayPassPending = true;
}

// A fresh replay: back to the start, playing, normal speed.
static void ReplayPlaybackStarted();

// Game thread: start whatever the worker finished downloading, and seek once it is playing.
static void ReplayPlaybackTick()
{
	// The launcher starts the game with the pass in its environment when the panel opened a replay
	// while the game was closed. Read once - it is a one-time pass, and it must not reach the log.
	static bool s_EnvRead = false;
	if (!s_EnvRead)
	{
		s_EnvRead = true;
		char buf[128] = { 0 };
		const DWORD n = GetEnvironmentVariableA("RVCLIENT_REPLAY_PASS", buf, sizeof(buf));
		if (n > 0 && n < sizeof(buf))
		{
			PatchQueueReplay(buf);
			SetEnvironmentVariableA("RVCLIENT_REPLAY_PASS", nullptr);
			RVLog::Line("REPLAY", "a recorded match was opened from the panel - fetching it");
		}
	}
	// The game's own menu asked to leave (ProcessEvent parked it).
	if (g_ReplayLeaveWanted)
	{
		g_ReplayLeaveWanted = false;
		ReplayLeave();
		return;
	}
	// A pass handed over by the launcher (environment on launch, or the bridge while running).
	if (g_ReplayPassPending && !g_ReplayFetching)
	{
		AcquireSRWLockExclusive(&g_ReplayPassLock);
		const std::string pass = g_ReplayPassWanted;
		g_ReplayPassWanted.clear();
		ReleaseSRWLockExclusive(&g_ReplayPassLock);
		g_ReplayPassPending = false;
		// Not while they are playing. Starting a replay travels the world, so a moderator who clicks
		// Review Replay in the middle of their own match would simply be thrown out of it - and the
		// pass is one-use, so it would be spent on a replay nobody watched either. The pass is dropped
		// and said out loud instead: the panel will mint another one when they are back at the menu.
		// (A replay IS allowed while another replay is playing - that is just switching matches.)
		if (InMatchWorld() && !ReplayActiveLeaf())
		{
			RVLog::Line("REPLAY", "a replay was opened while in a match - left the match alone");
			Notice::Show(L"Not while you are playing",
				L"That recorded match cannot be opened in the middle of a game. Finish or leave this "
				L"match, then open it again from the panel.");
			return;
		}
		StartReplayFetch(pass);
		return;
	}
	if (!g_ReplayReady) return;
	AcquireSRWLockExclusive(&g_ReplayPassLock);
	const std::string name = g_ReplayStartedName;
	g_ReplayStartedName.clear();
	ReleaseSRWLockExclusive(&g_ReplayPassLock);
	g_ReplayReady = false;
	AcquireSRWLockExclusive(&g_ReplayPassLock);
	g_ReplayDemoName = name;             // so a later jump can play it again instead of scrubbing twice
	ReleaseSRWLockExclusive(&g_ReplayPassLock);
	g_ReplayScrubsDone = 0;              // a fresh session: its first scrub is allowed
	g_ReplayRestartTo = 0;               // if this was a jump's restart, it is playing again now
	++t_RVOwnCall;
	PlayDemoByName(name);   // a streamed recording goes through PlayReplay with the HTTP streamer
	--t_RVOwnCall;
	RVLog::Line("REPLAY", ("demoplay " + name).c_str());
	// So the launcher can offer a way back to the lobby while this is on.
	{
		AcquireSRWLockShared(&g_ReplayPassLock);
		const std::string id = g_ReplayMatchId;
		ReleaseSRWLockShared(&g_ReplayPassLock);
		Bridge::Send("REPLAYON|" + id);
	}
	ReplayPlaybackStarted();
	g_ReplayStartedAt = GetTickCount64();   // watched by ReplayStartWatchdogTick below
	if (g_ReplaySeekMs > 0)
	{
		const int seconds = g_ReplaySeekMs / 1000;
		g_ReplaySeekMs = 0;
		// Seeking needs the replay to be up first; the camera tick below settles it.
		std::thread([seconds]() {
			Sleep(4000);
			g_ReplaySeekWanted = seconds;
		}).detach();
	}
}

// ---- Replay playback: who the camera follows -------------------------------------------------
// A replay recorded by the SERVER has no "recording player", so the engine's replay spectator opens
// on a default camera - which is why a replay starts looking at the island instead of at somebody.
// The roster comes from the match's own PlayerStates in the replay world, and the camera is moved
// locally: live spectate asks the server with ServerViewNextPlayer, and in a replay there is no
// server to ask. SetViewTargetWithBlend is the same call the server makes for live spectate.
static int g_ReplayIndex = 0;          // which of the roster the camera is on
static ULONGLONG g_ReplayQuietUntil = 0;   // nothing is touched before this (the world is rebuilding)
static bool g_ReplayAttached = false;  // the camera has been put on somebody in this replay
static AActor* g_ReplayWatched = nullptr;
static char g_ReplayWatchedName[80] = { 0 };   // who the camera is on, for the Report key
static long long g_ReplayWatchedAccount = 0;   // ... and their account (0 = a bot: not reportable)
static int g_ReplayCount = 0;                  // how many are in this replay's roster

// Where playback is, near enough to point a report at. The engine's own demo clock is not read (this
// build has no RVA for it), so this counts real time since the last start, pause, seek or speed
// change. That is why the moment is always SHOWN as well as used - the panel never pretends it is
// frame-exact, and a seek lands on the nearest checkpoint anyway.
static bool g_ReplayPaused = false;
static double g_ReplaySpeed = 1.0;
static int g_ReplayPosBaseMs = 0;
static ULONGLONG g_ReplayPosSince = 0;

// The demo driver's own clock: total length and where playback is, in seconds. Not in the SDK - found
// 2026-10-30 with -RVReplayTimeProbe on a streamed replay (UDemoNetDriver +0x764 total = the log's
// "DemoTime: 181.20", +0x768 current, running from the live end to the finish). False = no replay
// or the values make no sense.
static bool ReplayDriverTimesLeaf(float* cur, float* total)
{
	__try
	{
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		const uint8_t* d = w ? reinterpret_cast<const uint8_t*>(w->DemoNetDriver) : nullptr;
		if (!d) return false;
		const float t = *reinterpret_cast<const float*>(d + 0x764), c = *reinterpret_cast<const float*>(d + 0x768);
		if (!(t > 0.5f && t < 36000.f) || !(c >= 0.f && c <= t + 2.f)) return false;
		*cur = c; *total = t;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static int ReplayPositionMs()
{
	// The replay's own clock when it can be read: right after a seek, a live start or a stall, where
	// counting from when playback began is not.
	float c = 0, t = 0;
	if (ReplayDriverTimesLeaf(&c, &t)) return (int)(c * 1000.f);
	if (g_ReplayPaused || !g_ReplayPosSince) return g_ReplayPosBaseMs;
	const ULONGLONG now = GetTickCount64();
	return g_ReplayPosBaseMs + (int)((double)(now - g_ReplayPosSince) * g_ReplaySpeed);
}
static void ReplayMarkPosition(int ms)
{
	g_ReplayPosBaseMs = ms < 0 ? 0 : ms;
	g_ReplayPosSince = GetTickCount64();
}

// A pawn the camera may safely be pointed at. IsLiveObjectPtrClient only rejects objects that are
// being destroyed, which is not enough here: a GObjects scan also turns up class default objects and
// blueprint archetypes of the character class. They are not dying and they have no world, so the
// camera manager reads off the end of them - that is an access violation at +0x114 a few seconds
// later, with no Client.dll frames in the stack. Same rule as the spectator widget scans.
static bool ReplayUsablePawnLeaf(APawn* p)
{
	__try
	{
		if (!p || !p->Class) return false;
		if (p->Flags & 0x60000000) return false;   // RF_BeginDestroyed | RF_FinishDestroyed
		if (p->Flags & 0x10) return false;         // RF_ClassDefaultObject
		if (p->Flags & 0x20) return false;         // RF_ArchetypeObject
		if (!p->RootComponent) return false;       // a template has no components in a world
		// A real actor lives under a Level; a template lives under its own UClass.
		UClass* classCls = UClass::StaticClass();
		UObject* o = p->Outer;
		for (int i = 0; o && i < 16; i++, o = o->Outer)
			if (classCls && o->Class == classCls) return false;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Dev only (-RVReplayTimeProbe): every 3 s, every float in the demo driver that looks like a time in
// seconds, so the driver's current/total time fields can be found (they are not in the SDK).
static bool ReplayTimeProbeRead(char* line, size_t cap)
{
	__try
	{
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		const uint8_t* d = w ? reinterpret_cast<const uint8_t*>(w->DemoNetDriver) : nullptr;
		if (!d) return false;
		int n = _snprintf_s(line, cap, _TRUNCATE, "probe");
		for (int off = 0x28; off < 0x12D8 && n > 0 && n < (int)cap - 32; off += 4)
		{
			const float f = *reinterpret_cast<const float*>(d + off);
			if (f >= 1.0f && f <= 3600.0f && f != floorf(f))
				n += _snprintf_s(line + n, cap - n, _TRUNCATE, " %X=%.2f", off, f);
		}
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static void ReplayTimeProbeLeaf()
{
	static const bool on = TestArg(L"-RVReplayTimeProbe") != nullptr;
	static ULONGLONG last = 0;
	if (!on || GetTickCount64() - last < 3000) return;
	last = GetTickCount64();
	char line[2048];
	if (ReplayTimeProbeRead(line, sizeof(line))) RVLog::Line("REPLAYPROBE", line);
}

// True while a replay is being played (or recorded - a client never records, so this means playback).
static bool ReplayActiveLeaf()
{
	__try
	{
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		return w && w->DemoNetDriver != nullptr;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Everyone the replay knows about, in a fixed order, with the pawn each one has right now. A player
// who has been knocked out keeps their place in the list with no pawn, so the order never shifts
// under the arrow keys partway through a match.
static APlayerState* ReplayPawnStateLeaf(APawn* p);   // defined below, with the other leaves

static void ReplayCharacterStatesLeaf(UClass* characterCls, std::vector<APawn*>& pawns, std::vector<APlayerState*>& states)
{
	if (!characterCls) return;
	const int32_t count = SpecObjectCount();
	for (int32_t i = 0; i < count && pawns.size() < 100; i++)
	{
		UObject* o = SpecObjectAtLeaf(i, nullptr);
		if (!o || !SpecIsALeaf(o, characterCls)) continue;
		APawn* pw = (APawn*)o;
		if (!ReplayUsablePawnLeaf(pw)) continue;
		pawns.push_back(pw);
		states.push_back(ReplayPawnStateLeaf(pw));
	}
}

// Fallback: the characters in the replay world, found the same guarded way the spectator finds
// objects. A replay spectator does not always get PlayerState->PawnPrivate (it is not replicated to
// it the way it is to a live client), so the roster above can come back with names and no bodies.
static void ReplayScanClassLeaf(UClass* cls, std::vector<APawn*>& out, int* seen, int* rejected)
{
	if (!cls) return;
	const int32_t count = SpecObjectCount();
	for (int32_t i = 0; i < count && (int)out.size() < 100; i++)
	{
		UObject* o = SpecObjectAtLeaf(i, nullptr);
		if (!o || !SpecIsALeaf(o, cls)) continue;
		(*seen)++;
		if (!ReplayUsablePawnLeaf((APawn*)o)) { (*rejected)++; continue; }
		out.push_back((APawn*)o);
	}
}

// Somebody for the camera to watch. A replay must never sit staring at the island: if the match's
// own character class turns up nobody (the world is still streaming in, or this replay's pawns are
// of some other class), it widens out to any character and then to any pawn at all, and says in the
// log what it looked at. Only when there is genuinely nothing in the world does it come back empty.
static void ReplayCharactersLeaf(std::vector<APawn*>& out)
{
	// StaticClass() caches a one-time lookup and is called unguarded all over this file; it also
	// builds a std::string inside, which is why it cannot sit in a __try. Everything that touches a
	// live object is guarded in ReplayScanClassLeaf below.
	UClass* sheik = ASheikCharacter::StaticClass();
	UClass* character = ACharacter::StaticClass();
	UClass* pawn = APawn::StaticClass();

	int seen = 0, rejected = 0;
	ReplayScanClassLeaf(sheik, out, &seen, &rejected);
	if (out.empty()) ReplayScanClassLeaf(character, out, &seen, &rejected);
	if (out.empty()) ReplayScanClassLeaf(pawn, out, &seen, &rejected);

	if (out.empty() && seen > 0)
	{
		// Something IS there and every one of them was turned down - say so, with the count, rather
		// than leaving a camera pointed at scenery and no reason why.
		static ULONGLONG s_Said = 0;
		const ULONGLONG nowMs = GetTickCount64();
		if (nowMs - s_Said > 5000)
		{
			s_Said = nowMs;
			char line[140];
			_snprintf_s(line, sizeof(line), _TRUNCATE,
				"replay: %d character(s)/pawn(s) in the world, all turned down (%d) - nobody to watch", seen, rejected);
			RVLog::Line("REPLAY", line);
		}
	}
}

static bool ReplayHasGameStateLeaf(UWorld* w)
{
	__try { return w && w->GameState != nullptr; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool ReplaySetViewLeaf(APlayerController* pc, AActor* target)
{
	__try
	{
		if (!pc || !target) return false;
		pc->SetViewTargetWithBlend(target, 0.f, (EViewTargetBlendFunction)0, 0.f, false);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// PlayerNamePrivate @PS+0x300, read the same way the lobby name fix reads it.
static void ReplayNameLeaf(APlayerState* ps, char* out, size_t cap)
{
	out[0] = 0;
	// The fallback roster is pawns found in the world, with no PlayerState beside them (see
	// ReplayCharactersLeaf) - that is a null here, not a fault worth taking an exception over.
	if (!ps) return;
	__try
	{
		struct FStringLayout { wchar_t* Data; int32_t Count; int32_t Max; };
		auto* f = reinterpret_cast<FStringLayout*>(reinterpret_cast<uint8_t*>(ps) + 0x300);
		if (!f->Data || f->Count <= 1) return;
		WideCharToMultiByte(CP_UTF8, 0, f->Data, -1, out, (int)cap, nullptr, nullptr);
		out[cap - 1] = 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; }
}

// The PlayerState a pawn itself points at (APawn::PlayerState @ +0x240). This is the way back to a
// name for a body found by scanning the world: APawn::PlayerState is a replicated property and does
// reach a replay viewer, while APlayerState::PawnPrivate is set locally by the server and does not -
// which is why a server-recorded replay gives a roster of names with no bodies, and a world full of
// bodies with (until this) no names.
// What the camera was actually put on, read back from the engine after the fact. The point is the
// LAST field: if the view target is not the pawn we just asked for, the engine overrode us and no
// amount of "watching Alice" in the log means anything.
struct ReplayAttachFacts
{
	bool ok = false, isCharacter = false;
	UObject* pawn = nullptr;
	UObject* ps = nullptr;
	UObject* view = nullptr;
};
static ReplayAttachFacts ReplayAttachFactsLeaf(APlayerController* pc, APawn* p, UClass* characterCls)
{
	ReplayAttachFacts f;
	__try
	{
		f.pawn = (UObject*)p;
		f.isCharacter = p && characterCls && p->IsA(characterCls);
		f.ps = p ? (UObject*)*(APlayerState**)((uint8_t*)p + 0x240) : nullptr;   // APawn::PlayerState
		f.view = (pc && pc->PlayerCameraManager) ? (UObject*)pc->PlayerCameraManager->ViewTarget.Target : nullptr;
		f.ok = true;
		return f;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return f; }
}

static APlayerState* ReplayPawnStateLeaf(APawn* p)
{
	__try
	{
		if (!p) return nullptr;
		APlayerState* ps = *(APlayerState**)((uint8_t*)p + 0x240);
		return ps && IsLiveObjectPtrClient((AActor*)ps) ? ps : nullptr;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

static void ReplayLogViewerOnce(APlayerController* pc);   // defined with the free camera below

// One line, once per replay, naming what the recording actually put in the world: how many player
// characters, how many pickups/crates, how many player states. Without it there is no way to tell a
// replay that is missing its players from one that is missing its loot - which is exactly the
// question that kept coming back.
// What the GAME's own UI is doing during a replay. Live spectate gets a real spectator bar from the
// game - WBP_SheikSpectatorInputPrompts, with Next player / Free camera / Leave match / Match info -
// and the whole point of reusing it is that its own menu and its own mouse handling come with it.
// Before any of that can be shown, we have to know whether those widgets EXIST in a replay world and
// are merely hidden, or are never built at all. One line, once per replay, naming every Sheik widget
// that is up - nothing here changes anything.
static void ReplayUiCensusOnce()
{
	if (g_ReplayUiCensusDone) return;
	UClass* widgetCls = UUserWidget::StaticClass();
	if (!widgetCls) return;
	std::vector<std::string> seen;
	const int32_t count = SpecObjectCount();
	for (int32_t i = 0; i < count && seen.size() < 40; i++)
	{
		UObject* o = SpecObjectAtLeaf(i, nullptr);
		if (!o || !SpecIsALeaf(o, widgetCls) || SpecIsTemplateLeaf(o)) continue;
		const std::string n = o->GetName();
		// Only the ones that could plausibly be the spectator bar or a menu.
		if (n.find("Spectator") == std::string::npos && n.find("Prompt") == std::string::npos
			&& n.find("Menu") == std::string::npos && n.find("Pause") == std::string::npos) continue;
		std::string base = n.substr(0, n.find_last_of('_'));
		bool had = false;
		for (const std::string& x : seen) if (x == base) { had = true; break; }
		if (!had) seen.push_back(base);
	}
	g_ReplayUiCensusDone = true;
	std::string line = "replay UI: ";
	if (seen.empty()) line += "no spectator or menu widget is up at all";
	else for (size_t i = 0; i < seen.size(); i++) line += (i ? ", " : "") + seen[i];
	RVLog::Line("REPLAY", line.c_str());
}

static void ReplayWorldCensusOnce()
{
	if (g_ReplayCensusDone) return;
	// Every StaticClass() first: they build a std::string inside, and this walk must stay a plain
	// loop over the already-guarded Spec* helpers (SpecObjectAtLeaf / SpecIsALeaf do the guarding),
	// the same way ReplayScanClassLeaf does it.
	UClass* chCls = ASheikCharacter::StaticClass();
	// By name: this SDK declares AIGInteractablePickup but does not define its StaticClass(), and the
	// replay's own export list calls the module IGActorSystem (see the .replay strings).
	static UClass* s_PickCls = nullptr;
	if (!s_PickCls) s_PickCls = UObject::FindObject<UClass>("Class IGActorSystem.IGInteractablePickup");
	UClass* pickCls = s_PickCls;
	UClass* psCls = APlayerState::StaticClass();
	UClass* pawnCls = APawn::StaticClass();
	if (!chCls) return;
	g_ReplayCensusDone = true;
	int chars = 0, picks = 0, states = 0, pawns = 0;
	const int32_t count = SpecObjectCount();
	for (int32_t i = 0; i < count; i++)
	{
		UObject* o = SpecObjectAtLeaf(i, nullptr);
		if (!o) continue;
		if (SpecIsALeaf(o, chCls)) chars++;
		else if (pickCls && SpecIsALeaf(o, pickCls)) picks++;
		else if (psCls && SpecIsALeaf(o, psCls)) states++;
		else if (pawnCls && SpecIsALeaf(o, pawnCls)) pawns++;
	}
	char line[200];
	_snprintf_s(line, sizeof(line), _TRUNCATE,
		"replay world: %d character(s), %d pickup(s)/crate(s), %d player state(s), %d other pawn(s)",
		chars, picks, states, pawns);
	RVLog::Line("REPLAY", line);
}

// Everything a seek has to undo first. "demoscrub" rebuilds the world from a checkpoint, which
// destroys every actor in it - including the character the camera is on and the one we locally
// possessed for its HUD. The engine's camera manager goes on reading whatever it was pointed at, and
// that is the access violation at +0x114 a few seconds later with no Client.dll frames in the stack
// (one happened on 2026-10-20 three seconds after two scrubs). So the camera is parked on our own
// spectator pawn - or the controller itself - and the borrowed pawn is released, before the scrub.
static void ReplayParkCameraLeaf(APlayerController* pc)
{
	__try
	{
		if (!pc) return;
		// GIVE THE CHARACTER BACK THE WAY IT WAS TAKEN.
		//
		// The watched character's real HUD is put up by possessing it locally - ClientRestart, in
		// BorrowWatchedLeaf. Undoing that by hand (Pawn = null, Controller = null) leaves the engine
		// half possessed: PlayerState->PawnPrivate, the pawn's owner, the input stack and the
		// camera's own copies all still point at a character the rebuild is about to destroy, and a
		// second or two later the engine reads one of them. UnPossess is the engine's own undo and
		// clears every one of them, so there is nothing of a dead world left to read.
		if (pc->Pawn) pc->UnPossess();
		if (g_SpecBorrowed && IsLiveObjectPtrClient(g_SpecBorrowed))
			((APawn*)g_SpecBorrowed)->Controller = nullptr;
		*(APawn**)((uint8_t*)pc + 0x250) = nullptr;   // AController::Pawn
		pc->AcknowledgedPawn = nullptr;
		// The CONTROLLER, not our spectator pawn: the spectator pawn is an actor in the replay's
		// world and the rebuild destroys it too, so parking there just moves the dead pointer the
		// engine's camera manager is about to read. A player controller survives the scrub.
		pc->SetViewTargetWithBlend((AActor*)pc, 0.f, (EViewTargetBlendFunction)0, 0.f, false);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Whether a PlayerState in the replay is a bot (APlayerState::bIsABot is replicated).
static bool ReplayStateIsBotLeaf(APlayerState* ps)
{
	__try { return ps && ps->bIsABot; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}

// Build what can be watched right now: the match's own player list first, in its own order, each
// matched to a body in the world by the PlayerState that body points at - then anything else alive
// (bots) appended. Only characters ever get in here. The old code widened its search until it
// accepted "any pawn at all", which is how the camera ended up on a spectator pawn and, once, on the
// frontend's menu pawn.
static void ReplayBuildRosterLeaf(UClass* characterCls)
{
	std::vector<APawn*> pawns;
	std::vector<APlayerState*> states;
	ReplayCharacterStatesLeaf(characterCls, pawns, states);

	std::vector<ReplayRosterEntry> rows;
	std::vector<bool> used(pawns.size(), false);
	char who[80];

	// The match's own list keeps its slots whether or not anyone is in the world for them.
	for (const ReplayParticipant& p : g_ReplayParticipants)
	{
		ReplayRosterEntry e;
		e.name = p.name;
		e.accountId = p.accountId;
		e.place = p.place;
		for (size_t i = 0; i < pawns.size(); i++)
		{
			if (used[i] || !states[i]) continue;
			ReplayNameLeaf(states[i], who, sizeof(who));
			if (!who[0] || _stricmp(who, p.name.c_str()) != 0) continue;
			used[i] = true;
			e.pawn = (AActor*)pawns[i];
			e.state = states[i];
			e.hasBody = true;
			break;
		}
		rows.push_back(e);
	}
	// A player who took over a bot was shown as OUT for the rest of the replay while they were alive and
	// playing (owner, 2026-11-02): their participant name and the name on their character did not match
	// exactly, so no body was found for them. Second pass, for the ones still without a body: the same
	// name ignoring case, spaces and symbols; then, when exactly one participant and exactly one human
	// character are left over, they are the same person. Bots never take a participant's slot here.
	{
		auto fold = [](const char* n) { std::string k; for (const char* c = n; *c; c++) { const unsigned char u = (unsigned char)*c; if (u >= 0x80 || isalnum(u)) k += (char)tolower(u); } return k; };
		std::vector<size_t> spareHumans;
		for (size_t i = 0; i < pawns.size(); i++)
		{
			if (used[i] || !states[i] || ReplayStateIsBotLeaf(states[i])) continue;
			spareHumans.push_back(i);
		}
		std::vector<size_t> bodiless;
		for (size_t r = 0; r < rows.size(); r++) if (!rows[r].hasBody) bodiless.push_back(r);
		for (size_t r : bodiless)
		{
			const std::string want = fold(rows[r].name.c_str());
			if (want.empty()) continue;
			for (size_t i : spareHumans)
			{
				if (used[i]) continue;
				ReplayNameLeaf(states[i], who, sizeof(who));
				if (fold(who) != want) continue;
				used[i] = true; rows[r].pawn = (AActor*)pawns[i]; rows[r].state = states[i]; rows[r].hasBody = true;
				break;
			}
		}
		std::vector<size_t> stillOut, stillHuman;
		for (size_t r : bodiless) if (!rows[r].hasBody) stillOut.push_back(r);
		for (size_t i : spareHumans) if (!used[i]) stillHuman.push_back(i);
		if (stillOut.size() == 1 && stillHuman.size() == 1)
		{
			const size_t r = stillOut[0], i = stillHuman[0];
			used[i] = true; rows[r].pawn = (AActor*)pawns[i]; rows[r].state = states[i]; rows[r].hasBody = true;
		}
		// Once per replay: who is still without a body next to which human characters nobody claimed -
		// the next report of this bug then says what the names were.
		static std::string s_LastMismatch;
		std::string msg;
		for (size_t r : bodiless) if (rows[r].hasBody) msg += " matched '" + rows[r].name + "' loosely;";
		for (size_t i : stillHuman) if (!used[i]) { ReplayNameLeaf(states[i], who, sizeof(who)); msg += std::string(" unclaimed human '") + who + "';"; }
		if (!msg.empty() && msg != s_LastMismatch) { s_LastMismatch = msg; RVLog::Line("REPLAY", "roster:" + msg); }
	}
	// Everything else with a body: bots, or a player the record never resolved. Watchable, and the
	// report key refuses them rather than guessing at an account.
	//
	// BY NAME, not in the order the world happened to be walked in. That order changes every time
	// the roster is rebuilt - actors come and go - so slot 5 was one bot one second and another the
	// next, and picking a name in the launcher put the camera on somebody else entirely.
	std::vector<ReplayRosterEntry> extra;
	for (size_t i = 0; i < pawns.size(); i++)
	{
		if (used[i]) continue;
		ReplayRosterEntry e;
		ReplayNameLeaf(states[i], who, sizeof(who));
		e.name = who[0] ? who : "a player";
		e.bot = true;
		e.hasBody = true;
		e.pawn = (AActor*)pawns[i];
		e.state = states[i];
		extra.push_back(e);
	}
	std::sort(extra.begin(), extra.end(), [](const ReplayRosterEntry& a, const ReplayRosterEntry& b)
	{
		const int by = _stricmp(a.name.c_str(), b.name.c_str());
		return by != 0 ? by < 0 : a.pawn < b.pawn;   // two bots of the same name: a fixed order all the same
	});
	for (const ReplayRosterEntry& e : extra) rows.push_back(e);
	g_ReplayRoster.swap(rows);
}

// True once the replay's own world is up - not the menu we were standing in when playback started.
// A demo net driver exists the instant "demoplay" is accepted, long before the map has travelled,
// and attaching in that window is what once put the camera on BP_FrontendDefaultPawn.
static bool ReplayWorldReady()
{
	if (!ReplayActiveLeaf()) return false;
	UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
	if (!w || !ReplayHasGameStateLeaf(w)) return false;
	return InMatchWorld();
}

static int ReplayDownOutLeaf(AActor* pawn);   // 0 up, 1 down, 2 out (defined with the HUD reader)

// Where an actor is, or nothing. Used to follow a fight rather than a list order.
static bool ReplayActorPosLeaf(AActor* a, FVector* out)
{
	__try
	{
		if (!a || !IsLiveObjectPtrClient(a)) return false;
		*out = a->K2_GetActorLocation();
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The roster entry closest to `where`, skipping `notThis` and anyone with no body. This is what a
// knockout hands the camera to: whoever is still standing nearest to where it happened is almost
// always the one who did it, or the next fight - which is what somebody watching a report wants to
// see. Walking the list in order instead would cut to a player on the far side of the island.
static int ReplayNearestLeaf(const FVector& where, AActor* notThis)
{
	int best = -1;
	double bestDist = 0;
	for (size_t i = 0; i < g_ReplayRoster.size(); i++)
	{
		const ReplayRosterEntry& e = g_ReplayRoster[i];
		if (!e.hasBody || !e.pawn || e.pawn == notThis) continue;
		if (ReplayDownOutLeaf(e.pawn) == 2) continue;        // out of the match - not the fight
		FVector at;
		if (!ReplayActorPosLeaf(e.pawn, &at)) continue;
		const double dx = at.X - where.X, dy = at.Y - where.Y, dz = at.Z - where.Z;
		const double d = dx * dx + dy * dy + dz * dz;
		if (best < 0 || d < bestDist) { best = (int)i; bestDist = d; }
	}
	return best;
}

// Move the camera to roster entry `want` (wrapping), skipping entries with nobody to look at. dir
// says which way to keep looking when the wanted one has no body right now.
// How many of the match's players have a body in the world this instant. Used to tell a world that
// has settled from one that is still being streamed in after a jump.
static int ReplayBodiesNow(UClass* characterCls)
{
	ReplayBuildRosterLeaf(characterCls);
	int n = 0;
	for (const ReplayRosterEntry& e : g_ReplayRoster) if (e.hasBody && e.pawn) n++;
	return n;
}

static void ReplayViewIndex(int want, int dir)
{
	UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
	if (!w || !ReplayWorldReady()) return;
	static UGameplayStatics* s_Gs = nullptr;
	if (!s_Gs) s_Gs = UObject::FindObject<UGameplayStatics>();
	if (!s_Gs) return;
	APlayerController* pc = s_Gs->GetPlayerController(w, 0);
	if (!pc) return;
	ReplayLogViewerOnce(pc);

	UClass* characterCls = ASheikCharacter::StaticClass();   // builds a string inside: never in a __try
	ReplayBuildRosterLeaf(characterCls);

	const int n = (int)g_ReplayRoster.size();
	int withBody = 0;
	for (const ReplayRosterEntry& e : g_ReplayRoster) if (e.hasBody) withBody++;
	{
		static ULONGLONG s_Said = 0;
		const ULONGLONG nowMs = GetTickCount64();
		if (nowMs - s_Said > 2000)
		{
			s_Said = nowMs;
			char line[160];
			_snprintf_s(line, sizeof(line), _TRUNCATE, "replay: %d in the match, %d here now, want %d", n, withBody, want);
			RVLog::Line("REPLAY", line);
		}
	}
	if (withBody == 0)
	{
		// A seek closes the demo connection and rebuilds from a checkpoint: for a moment nothing is
		// there, then half-built actors are. Wait for it to settle rather than grabbing one.
		g_ReplayQuietUntil = GetTickCount64() + 1200;
		g_ReplayAttached = false;
		g_ReplayWatched = nullptr;
		return;
	}
	if (n <= 0) return;

	// The player the pass named (Review Replay from a report opens on the reported one).
	if (!g_ReplayWatchWanted.empty())
	{
		for (int i = 0; i < n; i++)
		{
			if (!g_ReplayRoster[i].hasBody) continue;
			if (_stricmp(g_ReplayRoster[i].name.c_str(), g_ReplayWatchWanted.c_str()) != 0) continue;
			RVLog::Line("REPLAY", ("opening on " + g_ReplayWatchWanted + " - the player the panel asked for").c_str());
			g_ReplayWatchWanted.clear();
			want = i;
			dir = 1;
			break;
		}
	}

	int at = ((want % n) + n) % n;
	for (int tries = 0; tries < n; tries++)
	{
		const ReplayRosterEntry& e = g_ReplayRoster[at];
		if (e.hasBody && e.pawn)
		{
			if (ReplaySetViewLeaf(pc, e.pawn))
			{
				g_ReplayIndex = at;
				g_ReplayAttached = true;
				g_ReplayWatched = e.pawn;
				strncpy_s(g_ReplayWatchedName, sizeof(g_ReplayWatchedName), e.name.c_str(), _TRUNCATE);
				g_ReplayWatchedAccount = e.bot ? 0 : e.accountId;
				g_ReplayCount = n;
				const int borrowed = SpecAdoptWatched(pc, e.pawn);
				char line[220];
				_snprintf_s(line, sizeof(line), _TRUNCATE, "replay: watching %s (%d of %d)%s%s",
					e.name.c_str(), at + 1, n, e.bot ? " [bot]" : "",
					borrowed == 1 ? " - their HUD too" : borrowed == 0 ? " - HUD not taken" : " - HUD faulted");
				RVLog::Line("REPLAY", line);
			}
			return;
		}
		at = ((at + (dir >= 0 ? 1 : -1)) % n + n) % n;
	}
}

struct ReplayViewerFacts
{
	bool ok = false, onlySpectator = false;
	UObject* pawn = nullptr;
	UObject* spectatorPawn = nullptr;
	UObject* viewTarget = nullptr;
};
static ReplayViewerFacts ReplayViewerFactsLeaf(APlayerController* pc)
{
	ReplayViewerFacts f;
	__try
	{
		if (!pc) return f;
		f.onlySpectator = pc->PlayerState && pc->PlayerState->bOnlySpectator;
		f.pawn = (UObject*)*(APawn**)((uint8_t*)pc + 0x250);   // AController::Pawn
		f.spectatorPawn = (UObject*)pc->SpectatorPawn;
		f.viewTarget = pc->PlayerCameraManager ? (UObject*)pc->PlayerCameraManager->ViewTarget.Target : nullptr;
		f.ok = true;
		return f;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return f; }
}
// GetName() builds a std::string, so it cannot sit inside the __try above (object unwinding).
static void ReplayLogViewerOnce(APlayerController* pc)
{
	if (g_ReplayViewerLogged) return;
	const ReplayViewerFacts f = ReplayViewerFactsLeaf(pc);
	if (!f.ok) return;
	g_ReplayViewerLogged = true;
	const std::string none = "none";
	std::string line = std::string("replay viewer: ") + (f.onlySpectator ? "engine spectator" : "ordinary controller")
		+ ", pawn=" + (f.pawn ? f.pawn->GetName() : none)
		+ ", own spectator pawn=" + (f.spectatorPawn ? f.spectatorPawn->GetName() : none)
		+ ", camera on=" + (f.viewTarget ? f.viewTarget->GetName() : none);
	RVLog::Line("REPLAY", line.c_str());
}

// Where the camera is right now, so the free camera starts exactly where the player was looking
// instead of jumping to the middle of the island.
static bool ReplayViewPoseLeaf(APlayerController* pc, FVector* pos, FRotator* rot)
{
	__try
	{
		if (!pc || !pc->PlayerCameraManager) return false;
		AActor* t = pc->PlayerCameraManager->ViewTarget.Target;
		if (!t) return false;
		*pos = t->K2_GetActorLocation();
		*rot = pc->GetControlRotation();
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Put the free camera where we worked out it should be. The spectator pawn carries the view, the
// controller carries the rotation - the camera manager reads both.
static bool ReplayFreeCamApplyLeaf(APlayerController* pc, const FVector& pos, const FRotator& rot)
{
	__try
	{
		if (!pc) return false;
		APawn* sp = (APawn*)pc->SpectatorPawn;
		if (!sp || (sp->Flags & 0x60000000)) return false;
		FHitResult hit{};
		sp->K2_SetActorLocation(pos, false, &hit, true);
		pc->SetControlRotation(rot);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The free camera: stop driving the watched character and put the view on our own spectator pawn -
// the same invisible body a moderator flies around in while spectating a live match. The pawn is the
// engine's (UDemoNetDriver spawns the replay's spectator); if this replay has none, nothing is forced
// and the view stays on a player.
static bool ReplayFreeCamOnLeaf(APlayerController* pc)
{
	__try
	{
		if (!pc) return false;
		APawn* sp = (APawn*)pc->SpectatorPawn;
		if (!sp || (sp->Flags & 0x60000000)) return false;
		if (g_SpecBorrowed && IsLiveObjectPtrClient(g_SpecBorrowed))
			((APawn*)g_SpecBorrowed)->Controller = nullptr;      // the watched one is not ours anymore
		*(APawn**)((uint8_t*)pc + 0x250) = nullptr;              // AController::Pawn
		pc->AcknowledgedPawn = nullptr;
		pc->SetIgnoreMoveInput(false);                           // our own body may move again
		pc->SetIgnoreLookInput(false);
		pc->SetViewTargetWithBlend((AActor*)sp, 0.25f, (EViewTargetBlendFunction)0, 0.f, false);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void ReplayStep(int dir);

static void ReplayFreeCamToggle()
{
	UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
	if (!w) return;
	static UGameplayStatics* s_Gs = nullptr;
	if (!s_Gs) s_Gs = UObject::FindObject<UGameplayStatics>();
	APlayerController* pc = s_Gs ? s_Gs->GetPlayerController(w, 0) : nullptr;
	if (!pc) return;
	if (g_ReplayFreeCam)
	{
		g_ReplayFreeCam = false;
		RVLog::Line("REPLAY", "free camera off - back on a player");
		ReplayStep(0);
		return;
	}
	ReplayLogViewerOnce(pc);
	if (!ReplayFreeCamOnLeaf(pc))
	{
		RVLog::Line("REPLAY", "free camera: this replay has no spectator pawn of its own - staying on the player");
		Notice::Show(L"No free camera in this replay",
			L"This recording did not come with a camera of its own, so the view stays with the players. "
			L"The arrows still move between them.");
		return;
	}
	g_ReplayFreeCam = true;
	g_SpecBorrowed = nullptr;
	g_SpecPc = nullptr;
	SpectatorHud::SetRealHud(false);     // nobody's HUD is ours while we are flying
	g_ReplayAttached = false;
	g_ReplayWatched = nullptr;
	// Start from the view the player already had, not from wherever the pawn happens to sit.
	g_FreeCamSeeded = ReplayViewPoseLeaf(pc, &g_FreeCamPos, &g_FreeCamRot);
	g_FreeCamHaveMouse = false;
	g_FreeCamLastTick = GetTickCount64();
	RVLog::Line("REPLAY", "free camera on - WASD to fly, mouse (hold right button) to look, arrows go back to a player");
}

// The pad, read with the rest of the replay keys further down.
static WORD ReplayPadButtons();
static bool ReplayPadState(XINPUT_STATE* out);
static float ReplayStickAxis(short v);

// Fly the free camera. Called every tick while it is on, and only then.
//
//   W A S D      move, relative to where you are looking
//   Space / Ctrl  straight up / straight down
//   Shift        three times the speed
//   right mouse  hold and move to look around (held, so the cursor is left alone otherwise)
//   pad          left stick moves, right stick looks, triggers go up and down
static void ReplayFreeCamTick()
{
	if (!g_ReplayFreeCam) return;
	UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
	if (!w) return;
	static UGameplayStatics* s_Gs = nullptr;
	if (!s_Gs) s_Gs = UObject::FindObject<UGameplayStatics>();
	APlayerController* pc = s_Gs ? s_Gs->GetPlayerController(w, 0) : nullptr;
	if (!pc) return;
	if (!g_FreeCamSeeded) g_FreeCamSeeded = ReplayViewPoseLeaf(pc, &g_FreeCamPos, &g_FreeCamRot);

	const ULONGLONG now = GetTickCount64();
	float dt = (float)(now - g_FreeCamLastTick) / 1000.f;
	g_FreeCamLastTick = now;
	if (dt <= 0.f) return;
	if (dt > 0.1f) dt = 0.1f;            // a hitch must not throw the camera across the island

	// Only while the game is the window being typed into.
	HWND fg = GetForegroundWindow();
	DWORD pid = 0;
	if (fg) GetWindowThreadProcessId(fg, &pid);
	if (pid != GetCurrentProcessId()) { g_FreeCamHaveMouse = false; return; }

	auto held = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };

	// ---- look -------------------------------------------------------------------------------
	float dYaw = 0.f, dPitch = 0.f;
	POINT m{};
	if (held(VK_RBUTTON) && GetCursorPos(&m))
	{
		if (g_FreeCamHaveMouse)
		{
			dYaw += (float)(m.x - g_FreeCamMouse.x) * 0.12f;
			dPitch -= (float)(m.y - g_FreeCamMouse.y) * 0.12f;
		}
		g_FreeCamMouse = m;
		g_FreeCamHaveMouse = true;
	}
	else g_FreeCamHaveMouse = false;

	const WORD pad = ReplayPadButtons();
	XINPUT_STATE xs;
	const bool havePad = ReplayPadState(&xs);
	if (havePad)
	{
		const float lx = ReplayStickAxis(xs.Gamepad.sThumbLX), ly = ReplayStickAxis(xs.Gamepad.sThumbLY);
		const float rx = ReplayStickAxis(xs.Gamepad.sThumbRX), ry = ReplayStickAxis(xs.Gamepad.sThumbRY);
		dYaw += rx * 140.f * dt;
		dPitch += ry * 110.f * dt;
		(void)lx; (void)ly;   // used below with the keyboard
	}

	g_FreeCamRot.Yaw += dYaw;
	g_FreeCamRot.Pitch += dPitch;
	if (g_FreeCamRot.Pitch > 88.f) g_FreeCamRot.Pitch = 88.f;
	if (g_FreeCamRot.Pitch < -88.f) g_FreeCamRot.Pitch = -88.f;
	g_FreeCamRot.Roll = 0.f;

	// ---- move -------------------------------------------------------------------------------
	const float rad = 3.14159265f / 180.f;
	const float cy = cosf(g_FreeCamRot.Yaw * rad), sy = sinf(g_FreeCamRot.Yaw * rad);
	const float cp = cosf(g_FreeCamRot.Pitch * rad), sp2 = sinf(g_FreeCamRot.Pitch * rad);
	const FVector fwd{ cp * cy, cp * sy, sp2 };
	const FVector right{ -sy, cy, 0.f };

	float f = 0.f, r = 0.f, u = 0.f;
	if (held('W')) f += 1.f;
	if (held('S')) f -= 1.f;
	if (held('D')) r += 1.f;
	if (held('A')) r -= 1.f;
	if (held(VK_SPACE)) u += 1.f;
	if (held(VK_CONTROL)) u -= 1.f;
	if (havePad)
	{
		f += ReplayStickAxis(xs.Gamepad.sThumbLY);
		r += ReplayStickAxis(xs.Gamepad.sThumbLX);
		u += ((float)xs.Gamepad.bRightTrigger - (float)xs.Gamepad.bLeftTrigger) / 255.f;
	}
	const float speed = (held(VK_SHIFT) || (pad & XINPUT_GAMEPAD_LEFT_THUMB)) ? 4200.f : 1300.f;
	g_FreeCamPos.X += (fwd.X * f + right.X * r) * speed * dt;
	g_FreeCamPos.Y += (fwd.Y * f + right.Y * r) * speed * dt;
	g_FreeCamPos.Z += (fwd.Z * f + u) * speed * dt;

	if (!ReplayFreeCamApplyLeaf(pc, g_FreeCamPos, g_FreeCamRot))
	{
		static ULONGLONG s_Said = 0;
		if (now - s_Said > 5000)
		{
			s_Said = now;
			RVLog::Line("REPLAY", "free camera: the spectator pawn went away - press F again or an arrow");
		}
	}
}

static void ReplayStep(int dir)
{
	g_ReplayWatchWanted.clear();         // the player is driving now, not the link that opened this
	g_ReplayFreeCam = false;             // an arrow always means "put me back on a player"
	// Recorded, not done: see g_ReplayWantIndex. A key press arrives on the game thread in a tick
	// that already knows the world is whole, but the same function is reached from the launcher and
	// from the panel, and those can arrive at any moment at all.
	if (dir == 0) g_ReplayWantIndex = g_ReplayIndex;
	else g_ReplayWantStep += (dir > 0 ? 1 : -1);
}

static void ReplayPlaybackStarted()
{
	g_ReplayPaused = false;
	g_ReplaySpeed = 1.0;
	g_ReplayFreeCam = false;
	g_ReplayViewerLogged = false;
	g_ReplayCensusDone = false;
	g_ReplayUiCensusDone = false;
	g_ReplayHudHidden = false;
	g_ReplayKeyAt = 0;
	g_ReplayLeaving = false;
	g_ReplayWatchedAccount = 0;
	g_ReplayRoster.clear();
	g_ReplayRoster.clear();
	// The roster arrives in pieces (the world is still streaming in), so the player we were asked to
	// open on may not be there for a second or two. Keep looking for them, but not for long - after
	// this the arrows are the player's alone.
	g_ReplayWatchUntil = GetTickCount64() + 20000;
	ReplayMarkPosition(0);
}

// ---- the replay's own controls ---------------------------------------------------------------
// Nothing here is bound in normal play: every one of these only runs while a replay is playing
// (GWorld->DemoNetDriver is set), so live spectate and a normal match are untouched.
//
//   Left / Right or D-pad Left / Right   the player on camera
//   Space or D-pad Up                    pause / play
//   [ / ] or LB / RB                     back / forward 10 seconds
//   , / . or D-pad Down                  slower / faster (D-pad Down cycles)
//   R or Y                               report the player on camera (opens the launcher's form)
//   Esc or B                             leave the replay
static void ReplayCmd(const wchar_t* cmd)
{
	++t_RVOwnCall;
	PatchExecuteConsoleCmd(cmd);
	--t_RVOwnCall;
}

static void ReplayPauseToggle()
{
	ReplayMarkPosition(ReplayPositionMs());
	g_ReplayPaused = !g_ReplayPaused;
	ReplayCmd(L"demopause");
	RVLog::Line("REPLAY", g_ReplayPaused ? "paused" : "playing again");
}

// Seeking rebuilds the world from a checkpoint, so it goes through the camera tick's seek path -
// that is the one place that also stops the camera being pointed at a half-built actor.
static void ReplaySeekBy(int deltaMs)
{
	const int want = ReplayPositionMs() + deltaMs;
	const int seconds = want < 1000 ? 1 : want / 1000;
	ReplayMarkPosition(seconds * 1000);
	g_ReplaySeekWanted = seconds;
	RVLog::Line("REPLAY", ((deltaMs < 0 ? "back to " : "forward to ") + std::to_string(seconds) + "s").c_str());
}

static void ReplaySpeedSet(double speed)
{
	ReplayMarkPosition(ReplayPositionMs());
	g_ReplaySpeed = speed;
	char cmd[40];
	_snprintf_s(cmd, sizeof(cmd), _TRUNCATE, "demospeed %.2f", speed);
	wchar_t wide[40] = { 0 };
	MultiByteToWideChar(CP_UTF8, 0, cmd, -1, wide, 40);
	ReplayCmd(wide);
	// "demospeed" only sets the playback time dilation: a paused replay stays paused, so the pause
	// state is left exactly as it was. Guessing otherwise would desync it from the engine, and since
	// "demopause" is a toggle that would make Space do the opposite of what the banner says.
	RVLog::Line("REPLAY", cmd);
}

static const double kReplaySpeeds[] = { 0.25, 0.5, 1.0, 1.5, 2.0 };
static int ReplaySpeedSlot()
{
	int at = 2;
	for (int i = 0; i < 5; i++) if (g_ReplaySpeed > kReplaySpeeds[i] - 0.01 && g_ReplaySpeed < kReplaySpeeds[i] + 0.01) at = i;
	return at;
}
static void ReplaySpeedStep(int dir, bool wrap)
{
	int at = ReplaySpeedSlot() + dir;
	if (wrap) at = ((at % 5) + 5) % 5;
	else if (at < 0) at = 0;
	else if (at > 4) at = 4;
	ReplaySpeedSet(kReplaySpeeds[at]);
}

// Report the player the camera is on. The launcher opens its own Report form with the player, the
// match and this moment already filled in - the backend then checks the match against its own
// record, so nothing here is taken on trust.
static void ReplayReportWatched()
{
	// Copied, not read in place: opening a second replay has the worker thread rewrite both of these.
	AcquireSRWLockShared(&g_ReplayPassLock);
	const std::string matchId = g_ReplayMatchId, modeName = g_ReplayModeName;
	ReleaseSRWLockShared(&g_ReplayPassLock);
	if (matchId.empty())
	{
		RVLog::Line("REPLAY", "report: this replay was not opened from the backend - nothing to attach it to");
		return;
	}
	if (!g_ReplayWatchedName[0])
	{
		RVLog::Line("REPLAY", "report: nobody is on camera yet");
		return;
	}
	// A bot has no account to report. Say so rather than sending a name the backend will refuse.
	if (g_ReplayWatchedAccount == 0)
	{
		RVLog::Line("REPLAY", "report: that one is a bot - there is no account to report");
		Notice::Show(L"Nothing to report there",
			L"That character is a bot, so there is no account behind it. Move to a player with the "
			L"arrows and press R again.");
		return;
	}
	// The account travels with the name: people rename, and the name on screen is the one they had
	// during the match. The backend checks both against its own record of who was in it.
	const std::string line = "REPORTCTX|" + matchId + "|" + std::to_string(ReplayPositionMs())
		+ "|" + std::string(g_ReplayWatchedName) + "|" + modeName
		+ "|" + std::to_string(g_ReplayWatchedAccount);
	Bridge::Send(line);
	RVLog::Line("REPLAY", ("report: handed " + std::string(g_ReplayWatchedName) + " to the launcher at "
		+ std::to_string(ReplayPositionMs() / 1000) + "s").c_str());
}

// Stopping the demo is only half of leaving. "demostop" takes the replay's connection down but
// leaves the client standing in the replay's own map with nothing driving it - a frozen island,
// which to a player is the black screen they would report. So the travel back to the menu is
// queued for a tick later: the two must not go out in one frame, because a travel is still
// mid-flight for several frames after the call returns and touching the world in that window
// crashes the game (Hook.h says the same about every other travel we trigger). "open Frontend" is
// the same command the dead-end recovery in Hook.cpp already uses to get back to the menu.
static ULONGLONG g_ReplayToMenuAt = 0;
static int g_ReplayToMenuTries = 0;

// Everything this replay session remembered, forgotten. Both ways out need it, and a second replay
// must not inherit the first one's camera, participant list or clock.
static void ReplayForgetSession()
{
	g_ReplayParticipants.clear();
	g_ReplayRoster.clear();
	g_ReplayWatchedAccount = 0;
	g_ReplayLenMs = 0;
	AcquireSRWLockExclusive(&g_ReplayPassLock);
	g_ReplayRegion.clear();
	g_ReplayServer.clear();
	ReleaseSRWLockExclusive(&g_ReplayPassLock);
	g_ReplayPlayedAtMs = 0;
	g_ReplayAttached = false;
	g_ReplayWatched = nullptr;
	g_ReplayWatchedName[0] = 0;
	g_ReplayIndex = 0;
	g_ReplayPaused = false;
	g_ReplaySpeed = 1.0;
	g_ReplayFreeCam = false;
	g_ReplayStartedAt = 0;
	g_ReplaySeekWanted = 0;
	g_ReplaySeekReadyAt = 0;
	g_ReplaySeeking = false;
	g_ReplaySeekSettling = false;
	g_ReplaySeekSettleFrom = 0;
	g_ReplayBodiesSeen = -1;
	g_ReplayBodiesSince = 0;
	g_ReplayScrubTo = 0;
	g_ReplayScrubAt = 0;
	g_ReplayScrubsDone = 0;
	g_ReplayRestartTo = 0;
	g_ReplayRestartPlayAt = 0;
	AcquireSRWLockExclusive(&g_ReplayPassLock);
	g_ReplayDemoName.clear();
	ReleaseSRWLockExclusive(&g_ReplayPassLock);
	g_ReplayWantIndex = -1;
	g_ReplayWantStep = 0;
	g_ReplayWantFreeCam = false;
}

static void ReplayLeave()
{
	if (g_ReplayLeaving) return;
	g_ReplayLeaving = true;
	RVLog::Line("REPLAY", "leaving the replay");

	// A window that exists only for this recording: leaving it is closing it. The player's own game
	// is a different process and never notices. The lines go out first so the launcher can take the
	// "watching" state down before the pipe drops, and the exit is deliberately blunt - there is
	// nothing in a replay viewer worth saving, and asking the engine to shut down from inside a demo
	// world is the very thing that crashes.
	if (ReplayViewerMode())
	{
		ReplayForgetSession();
		Bridge::Send("REPLAYOFF");
		Bridge::Send("REPLAYEXIT");
		RVLog::Line("REPLAY", "closing the replay window - the player's own game is untouched");
		Sleep(200);
		TerminateProcess(GetCurrentProcess(), 0);
		return;
	}
	// Off the character FIRST, for the same reason a seek does it: "demostop" tears the replay's world
	// down, and the camera manager must not be left pointing at an actor that is about to be destroyed
	// (the +0x114 access violation). The borrowed HUD is handed back at the same time - the menu's own
	// HUD belongs to the player, not to whoever we were watching.
	{
		static UGameplayStatics* s_LeaveGs = nullptr;
		UWorld* lw = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!s_LeaveGs) s_LeaveGs = UObject::FindObject<UGameplayStatics>();
		APlayerController* lpc = (s_LeaveGs && lw) ? s_LeaveGs->GetPlayerController(lw, 0) : nullptr;
		ReplayParkCameraLeaf(lpc);
	}
	g_SpecBorrowed = nullptr;
	g_SpecPc = nullptr;
	SpectatorHud::SetRealHud(false);
	SpectatorHud::SetReplay(L"", L"");
	{ SpectatorHud::ReplayPanel off; SpectatorHud::SetReplayPanel(off); }
	// THE WAY OUT IS THE LAUNCHER. This build cannot be brought out of a demo world from the inside:
	// "demostop" followed by a travel to the frontend crashes a few seconds later, every single time,
	// however carefully the camera is parked first, the borrowed HUD handed back, and every per-frame
	// job of ours stood down. So the launcher closes the game and starts it again - the player is back
	// at the lobby in about the time the travel used to take, and nothing crashes on the way.
	if (Bridge::IsConnected())
	{
		ReplayForgetSession();
		Bridge::Send("REPLAYEXIT");
		Bridge::Send("REPLAYOFF");
		RVLog::Line("REPLAY", "asked the launcher to close the game and bring it back at the lobby");
		g_ReplayLeaving = false;
		return;
	}
	// No launcher attached (a game started by hand): the old route is all there is. It may still
	// crash on the way out - but leaving someone parked in a dead replay world forever is worse.
	RVLog::Line("REPLAY", "no launcher attached - leaving from inside (demostop, then back to the menu)");
	// From here until the frontend is back, nothing of ours looks at the world: demostop tears it
	// down, the travel rebuilds it, and everything in between is half-built actors.
	QuietOurTicksFor(12000);
	ReplayCmd(L"demostop");
	ReplayForgetSession();
	g_ReplayToMenuAt = GetTickCount64() + 400;
	g_ReplayToMenuTries = 0;
}

// Game thread: the second half of leaving. Deliberately not in the camera tick - that one stops at
// its first check the moment the demo driver is gone, which is exactly when this still has to run.
// Menu-side tick: removes the recording a finished replay played (retried while the engine still
// holds it), and once per launch any downloads older versions left behind.
static void ReplayCleanupTick()
{
	if (ReplayActiveLeaf() || g_ReplayFetching || g_ReplayReady) return;
	const ULONGLONG now = GetTickCount64();
	if (!g_ReplayDeletePath.empty() && now >= g_ReplayDeleteAt)
	{
		if (DeleteFileW(g_ReplayDeletePath.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND || ++g_ReplayDeleteTries >= 12)
		{
			RVLog::Line("REPLAY", "the watched recording was removed from this PC");
			g_ReplayDeletePath.clear();
		}
		else g_ReplayDeleteAt = now + 5000;
	}
	static bool s_Swept = false;
	if (!s_Swept)
	{
		const std::wstring dir = DemosDirLeaf();
		if (dir.empty()) return;
		s_Swept = true;
		if (const int n = SweepDownloadedReplays(dir, L""))
			RVLog::Line("REPLAY", ("removed " + std::to_string(n) + " recording(s) left on this PC by earlier viewing").c_str());
	}
}

static void ReplayLeaveTick()
{
	if (!g_ReplayToMenuAt || GetTickCount64() < g_ReplayToMenuAt) return;
	if (++g_ReplayToMenuTries > 4)
	{
		g_ReplayToMenuAt = 0;
		g_ReplayLeaving = false;
		RVLog::Line("REPLAY", "could not travel back to the menu - the game is still on the replay's map");
		return;
	}
	++t_RVOwnCall;
	const bool sent = PatchExecuteConsoleCmd(L"open Frontend");
	--t_RVOwnCall;
	if (!sent) { g_ReplayToMenuAt = GetTickCount64() + 500; return; }   // engine not ready yet - try again
	QuietOurTicksFor(9000);   // the travel is away: stand down until the frontend is back
	g_ReplayToMenuAt = 0;
	g_ReplayLeaving = false;
	Bridge::Send("REPLAYOFF");
	RVLog::Line("REPLAY", "back at the menu - ready to play again");
	{
		AcquireSRWLockShared(&g_ReplayPassLock);
		const std::string demo = g_ReplayDemoName;
		ReleaseSRWLockShared(&g_ReplayPassLock);
		const std::wstring dir = DemosDirLeaf();
		if (!demo.empty() && !dir.empty() && demo.find(' ') == std::string::npos)   // a stream left no file
		{
			g_ReplayDeletePath = dir + std::wstring(demo.begin(), demo.end()) + L".replay";
			g_ReplayDeleteAt = GetTickCount64() + 10000;   // the demo driver lets go of it during the travel
			g_ReplayDeleteTries = 0;
		}
	}
}

// A replay that will not play must not leave the game sitting in a dead world either - a recording
// made by an older build, or a file that arrived damaged, and "demoplay" simply never brings a demo
// driver up. A minute is deliberately generous: loading the island legitimately takes tens of
// seconds, and a replay the engine rejects outright fails long before that, so this only ever fires
// for the case it is meant for.
static void ReplayStartWatchdogTick()
{
	if (!g_ReplayStartedAt) return;
	if (ReplayActiveLeaf()) { g_ReplayStartedAt = 0; return; }        // it is playing - nothing to do
	if (GetTickCount64() - g_ReplayStartedAt < 60000) return;
	g_ReplayStartedAt = 0;
	RVLog::Line("REPLAY", "the replay never started");
	// In its own window, say so and leave the window standing: closing it from under the message is
	// how someone ends up with no idea why nothing happened. They close it when they have read it.
	if (ReplayViewerMode())
	{
		Notice::Show(L"That recording would not play",
			L"The match could not be opened - the recording may have been made by a different version "
			L"of the game. You can close this window; your own game is not affected.");
		return;
	}
	Notice::Show(L"That recording would not play",
		L"The match could not be opened - the recording may have been made by a different version of "
		L"the game. Back to the lobby.");
	// The same single way out as any other leave (the launcher restarts the game; without one, the
	// in-engine travel). The game may already be standing on the replay's map, so this matters.
	g_ReplayLeaveWanted = true;
}

// The pad, read straight from XInput: a replay has no player for the engine to give the pad to, so
// the engine's own input never sees these presses. The game imports XINPUT1_3 itself.
typedef DWORD (WINAPI* ReplayXInputFn)(DWORD, XINPUT_STATE*);
// Asking XInput about a slot with nothing in it is slow (it goes out to the driver), so an empty
// slot is only re-checked every couple of seconds and the whole poll runs at most every 40 ms. The
// answer is remembered in between, which is what the key handler reads - it is called every tick.
static WORD ReplayPadButtons()
{
	static ReplayXInputFn s_Fn = nullptr;
	static bool s_Tried = false;
	if (!s_Tried)
	{
		s_Tried = true;
		HMODULE m = GetModuleHandleA("XINPUT1_3.dll");
		if (m) s_Fn = (ReplayXInputFn)GetProcAddress(m, "XInputGetState");
	}
	if (!s_Fn) return 0;

	static WORD s_Buttons = 0;
	static ULONGLONG s_At = 0;
	static bool s_Have[4] = { true, true, true, true };   // assume, then learn
	static ULONGLONG s_Probe = 0;
	const ULONGLONG nowMs = GetTickCount64();
	if (nowMs - s_At < 40) return s_Buttons;
	s_At = nowMs;
	const bool reprobe = nowMs - s_Probe > 2000;
	if (reprobe) s_Probe = nowMs;

	WORD buttons = 0;
	for (DWORD i = 0; i < 4; i++)
	{
		if (!s_Have[i] && !reprobe) continue;
		XINPUT_STATE st;
		ZeroMemory(&st, sizeof(st));
		const bool ok = s_Fn(i, &st) == ERROR_SUCCESS;
		s_Have[i] = ok;
		if (ok) buttons |= st.Gamepad.wButtons;
	}
	s_Buttons = buttons;
	return buttons;
}

// The whole pad state, for the free camera's sticks and triggers (the buttons alone are not enough).
// Same cached slot as ReplayPadButtons, same 40 ms poll.
static bool ReplayPadState(XINPUT_STATE* out)
{
	static ReplayXInputFn s_Fn = nullptr;
	static bool s_Tried = false;
	if (!s_Tried)
	{
		s_Tried = true;
		HMODULE m = GetModuleHandleA("XINPUT1_3.dll");
		if (m) s_Fn = (ReplayXInputFn)GetProcAddress(m, "XInputGetState");
	}
	if (!s_Fn || !out) return false;
	static XINPUT_STATE s_State;
	static ULONGLONG s_At = 0;
	static bool s_Have = false;
	const ULONGLONG nowMs = GetTickCount64();
	if (nowMs - s_At >= 40)
	{
		s_At = nowMs;
		s_Have = false;
		for (DWORD i = 0; i < 4 && !s_Have; i++)
		{
			XINPUT_STATE st;
			ZeroMemory(&st, sizeof(st));
			if (s_Fn(i, &st) == ERROR_SUCCESS) { s_State = st; s_Have = true; }
		}
	}
	if (s_Have) *out = s_State;
	return s_Have;
}

// A stick axis as -1..1, with the dead zone taken out so a resting stick does not drift the camera.
static float ReplayStickAxis(short v)
{
	const float dead = 8000.f;
	const float f = (float)v;
	if (f > dead) return (f - dead) / (32767.f - dead);
	if (f < -dead) return (f + dead) / (32767.f - dead);
	return 0.f;
}

// Edge + hold-repeat, so a held key or a leaned stick steps one player at a time rather than five.
struct ReplayKey
{
	bool down = false;
	ULONGLONG since = 0, next = 0;
	// True once per press, then again every 500 ms while it is held (250 ms of debounce first).
	bool Fired(bool isDown, bool repeats)
	{
		const ULONGLONG now = GetTickCount64();
		if (!isDown) { down = false; return false; }
		if (!down) { down = true; since = now; next = now + 500; return true; }
		if (!repeats || now < next) return false;
		next = now + 250;
		return true;
	}
};

static bool ReplayLauncherDriven();   // the launcher draws the replay's HUD (defined below)
extern HWND g_SpecWndShared;          // the game window once the spectator hook has found it

// The banner over a replay. The game's own HUD is up for whoever is on camera (the same borrowed HUD
// live spectate uses), so this adds only what that HUD cannot say: who it belongs to, how far through
// the match playback is, and which keys do what.
static void ReplayHudTick()
{
	static bool s_Up = false;
	if (!ReplayActiveLeaf() || (!g_ReplayAttached && !g_ReplayFreeCam))
	{
		if (s_Up)
		{
			s_Up = false;
			g_ReplayPanelUp = false;
			SpectatorHud::SetReplay(L"", L"");
			SpectatorHud::ReplayPanel off;
			SpectatorHud::SetReplayPanel(off);
		}
		return;
	}
	ReplayTimeProbeLeaf();
	static ULONGLONG s_Last = 0;
	const ULONGLONG nowMs = GetTickCount64();
	if (s_Up && nowMs - s_Last < 250) return;
	s_Last = nowMs;
	s_Up = true;

	// Once the world has settled, say what is in it - and what the game's own UI is doing.
	ReplayWorldCensusOnce();
	ReplayUiCensusOnce();
	// The game window has to be ours before a click can mean anything - live spectate installs this
	// too, and installing it twice is a no-op.
	SpecClickBlockTick(true);

	// The launcher has the controls (My Matches). Inside its Watch page the picture is left alone - the page has
	// the buttons under it; popped out into its own window (or full screen) the panel goes over the picture, as
	// in a replay the game plays by itself (owner 2026-10-30). The key list stays the launcher's.
	const bool launcherDriven = ReplayLauncherDriven();
	if (launcherDriven && !g_ReplayOverlayWanted)
	{
		if (g_ReplayPanelUp)
		{
			g_ReplayPanelUp = false;
			SpectatorHud::SetReplay(L"", L"");
			SpectatorHud::ReplayPanel off;
			SpectatorHud::SetReplayPanel(off);
			RVLog::Line("REPLAY", "inside the launcher - its own controls, no overlay on the game");
		}
		return;
	}

	// The panel: which match, where playback is, and everyone in it.
	{
		SpectatorHud::ReplayPanel panel;
		panel.on = true;
		panel.hidden = g_ReplayHudHidden;
		panel.freeCam = g_ReplayFreeCam;
		panel.paused = g_ReplayPaused;
		panel.speed = g_ReplaySpeed;
		panel.posSec = ReplayPositionMs() / 1000;
		// The control list is there when you arrive and for a while after you last used it, then it
		// gets out of the way of the match.
		panel.showKeys = !launcherDriven && (g_ReplayKeyAt == 0 || (nowMs - g_ReplayKeyAt) < 15000);
		panel.lenSec = g_ReplayLenMs / 1000;
		{
			// The recording's own length beats the match's (a streamed replay has no backend length, and
			// a live one grows): the timeline and a click on it then use the same scale.
			float c = 0, t = 0;
			if (ReplayDriverTimesLeaf(&c, &t))
			{
				panel.lenSec = (int)t;
				g_ReplayLenMs = (int)(t * 1000.f);
			}
		}
		{
			// Names come from the backend as UTF-8 (server and box names, players' names).
			auto wide = [](const std::string& s) {
				std::wstring w(s.size(), L'\0');
				const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
				w.resize(n > 0 ? n : 0);
				return w;
			};
			AcquireSRWLockShared(&g_ReplayPassLock);
			const std::string id = g_ReplayMatchId, mode = g_ReplayModeName, demo = g_ReplayDemoName;
			const std::string region = g_ReplayRegion, server = g_ReplayServer;
			ReleaseSRWLockShared(&g_ReplayPassLock);
			// A replay played straight from a stream has no backend match yet: its session name is its id.
			panel.matchId = wide(id.empty() ? demo : id);
			panel.mode = wide(mode);
			panel.region = wide(region);
			panel.server = wide(server);
			if (g_ReplayPlayedAtMs > 0)
			{
				// Unix ms -> the viewer's own clock, "Oct 30, 7:38 AM".
				ULARGE_INTEGER u;
				u.QuadPart = (ULONGLONG)g_ReplayPlayedAtMs * 10000ull + 116444736000000000ull;
				FILETIME ft{ u.LowPart, u.HighPart }, lft{};
				SYSTEMTIME st{};
				if (FileTimeToLocalFileTime(&ft, &lft) && FileTimeToSystemTime(&lft, &st))
				{
					static const wchar_t* kMon[] = { L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec" };
					wchar_t b[48];
					_snwprintf_s(b, 48, _TRUNCATE, L"%s %u, %u:%02u %s", kMon[(st.wMonth + 11) % 12], st.wDay,
						st.wHour % 12 ? st.wHour % 12 : 12, st.wMinute, st.wHour < 12 ? L"AM" : L"PM");
					panel.playedAt = b;
				}
			}
		}
		for (size_t i = 0; i < g_ReplayRoster.size(); i++)
		{
			const ReplayRosterEntry& e = g_ReplayRoster[i];
			SpectatorHud::ReplayPlayer rp;
			rp.name.assign(e.name.begin(), e.name.end());
			rp.bot = e.bot;
			rp.place = e.place;
			rp.watched = !g_ReplayFreeCam && (int)i == g_ReplayIndex;
			rp.out = !e.hasBody;
			panel.players.push_back(rp);
		}
		SpectatorHud::SetReplayPanel(panel);
		g_ReplayPanelUp = true;
	}

	wchar_t who[96] = { 0 };
	MultiByteToWideChar(CP_UTF8, 0, g_ReplayWatchedName[0] ? g_ReplayWatchedName : "a player", -1, who, 96);
	const int secs = ReplayPositionMs() / 1000;
	wchar_t speed[32] = { 0 };
	if (g_ReplaySpeed > 1.01 || g_ReplaySpeed < 0.99) _snwprintf_s(speed, 32, _TRUNCATE, L"   x%.2f", g_ReplaySpeed);
	wchar_t line[220];
	if (g_ReplayFreeCam)
		_snwprintf_s(line, 220, _TRUNCATE, L"REPLAY  free camera   %d:%02d%s%s",
			secs / 60, secs % 60, g_ReplayPaused ? L"   PAUSED" : L"", speed);
	// (the key line below switches with it)
	else
		_snwprintf_s(line, 220, _TRUNCATE, L"REPLAY  %s   (%d of %d)   %d:%02d%s%s",
			who, g_ReplayIndex + 1, g_ReplayCount > 0 ? g_ReplayCount : 1, secs / 60, secs % 60,
			g_ReplayPaused ? L"   PAUSED" : L"", speed);
	if (g_ReplayFreeCam)
	{
		SpectatorHud::SetReplay(line, L"WASD fly   \x2022   Space / Ctrl up / down   \x2022   Shift faster   \x2022   right mouse look   \x2022   \x2190 / \x2192 back to a player   \x2022   F stop flying   \x2022   Esc leave");
		return;
	}
	SpectatorHud::SetReplay(line,
		L"\x2190 / \x2192 player   \x2022   F free camera   \x2022   Space pause   \x2022   [ ] 10s   \x2022   , . speed   \x2022   R report   \x2022   Esc leave");
}

// ---------------------------------------------------------------------------
// What the replay can see about the player on camera
// ---------------------------------------------------------------------------
// The same facts the live spectator HUD shows - health, stamina, fame, the pods they have levelled,
// what is in their pockets and in their hand, the perks and the specials they picked up - except
// that in a replay there is no server to send them. They are read straight off the character the
// demo rebuilt, the same reads the server mod does for live spectate (ReadPawnInfoLeaf there), and
// the launcher draws them.
struct ReplayGear
{
	float hp, hpMax, st, stMax, fame, fameMax;
	int perkLvl;
	bool dbno, dead, inRing, star;
	std::string hand;                 // what they are holding
	std::string slot[4];              // the four pockets
	int dur[4];
	std::string perks;                // "Perk;Perk;..."
	float arms, core, legs;           // the stat pods
	std::string special[2];           // the two equipped specials (magazines)
	int tier[2];
};

// An object's class name, cleaned of anything the wire format cannot carry. Empty for an object
// that is not in the table any more - a pickup being destroyed is not a name, it is a crash.
static std::string ReplayClassName(UObject* c)
{
	if (!c || !IsLiveObjectPtrClient((AActor*)c)) return "";
	std::string out;
	for (char ch : c->GetName())
		if (ch != '|' && ch != ';' && ch != '~' && ch >= 0x20 && ch < 0x7F) out += ch;
	return out;
}

// 0 up, 1 knocked down, 2 knocked out, -1 unreadable. The feed is built from this changing.
static int ReplayDownOutLeaf(AActor* pawn)
{
	__try
	{
		AIGCharacter* ch = (AIGCharacter*)pawn;
		return ch->bIsDead ? 2 : ch->bIsDBNO ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// The numbers and the object pointers, under one guard: a character mid-destruction has garbage
// where its components were, and this runs every half second on whatever the camera is on.
struct ReplayGearRaw
{
	float hp, hpMax, st, stMax, fame, fameMax, arms, core, legs;
	int perkLvl, dur[4], tier[2];
	bool dbno, dead, inRing, star;
	UObject* hand;
	UObject* slot[4];
	UObject* perks[8];
	int perkN;
	UObject* special[2];
};
static bool ReplayReadGearLeaf(AActor* pawn, APlayerState* ps, UClass* psCommonCls, ReplayGearRaw* o)
{
	__try
	{
		memset(o, 0, sizeof(*o));
		AIGCharacter* ch = (AIGCharacter*)pawn;
		o->hp = ch->Health; o->hpMax = ch->MaxHealth;
		o->st = ch->Stamina; o->stMax = ch->MaxStamina;
		o->fame = ch->Fame; o->fameMax = ch->MaxFame;
		o->perkLvl = ch->CurrentPerkLevel;
		o->dbno = ch->bIsDBNO; o->dead = ch->bIsDead;
		o->inRing = ch->bWithinRing; o->star = ch->bIsSuperstarModeActive;
		if (UIGInventory* inv = ch->Inventory)
		{
			if (AIGInteractablePickup* it = inv->ItemInHand)
				if (IsLiveObjectPtrClient((AActor*)it)) o->hand = (UObject*)it->Class;
			// The replicated array itself, not GetItemInSlot: the index IS the slot (0 is the hand,
			// 1-4 the pockets - the same layout live spectate writes into), and reading it needs no
			// call into the game at all.
			for (int sl = 0; sl < 4 && sl + 1 < inv->Inventory.Count(); sl++)
			{
				const FIGInventoryItem& item = inv->Inventory[sl + 1];
				o->slot[sl] = (UObject*)item.ItemClass;
				o->dur[sl] = item.CurrentDurability;
			}
		}
		if (UIGActorPerkManager* pm = ch->PerkManager)
			for (int i = 0; i < pm->CharacterPerks.Count() && o->perkN < 8; i++)
				if (pm->CharacterPerks[i].PerkData) o->perks[o->perkN++] = (UObject*)pm->CharacterPerks[i].PerkData;
		// The pods (arms / core / legs): the game's own spectator data, on the player state.
		if (ps && psCommonCls && ps->IsA(psCommonCls))
		{
			const FSheikSpectatorInfo& si = ((ASheikPlayerStateCommon*)ps)->SpectatorInfo;
			o->arms = si.ArmsValue; o->core = si.CoreValue; o->legs = si.LegsValue;
		}
		if (UIGMovesetComponent* ms = ch->Moveset)
		{
			o->special[0] = (UObject*)ms->SpecialOneRepData.Move; o->tier[0] = (int)ms->SpecialOneRepData.Tier + 1;
			o->special[1] = (UObject*)ms->SpecialTwoRepData.Move; o->tier[1] = (int)ms->SpecialTwoRepData.Tier + 1;
		}
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---------------------------------------------------------------------------
// The launcher is the replay's HUD
// ---------------------------------------------------------------------------
// A GDI overlay over the game can manage a few lines of text. The launcher can show the match the
// way it deserves: everyone in it with their placement, who the camera is on, a timeline you can
// drag, speed, and Report right there next to the name. So the game sends what it is showing and
// takes its orders back, and the game window is left as what it is good at - the picture.
//
// The in-game panel stays for the one case the launcher cannot cover: a game started by hand, with
// nothing listening on the bridge. Nobody ends up in a replay with no controls at all.
// -RVReplayHud=1: THIS window draws the replay's HUD itself.
//
// A replay opened from My Matches is driven from the launcher page the player is already looking
// at, so the game carries no overlay. A replay opened from the admin panel is the other way round:
// the moderator is working in a browser, the launcher is not where they are, and a window with no
// HUD would tell them nothing - so that one draws the whole thing over the game, the way live
// spectate does.
static bool ReplayWantsOwnHud()
{
	static const bool s_On = wcsstr(GetCommandLineW(), L"-RVReplayHud") != nullptr;
	return s_On;
}

static bool ReplayLauncherDriven()
{
	return !ReplayWantsOwnHud() && Bridge::IsConnected();
}

// Orders from the launcher arrive on the pipe thread and are done on the game thread: everything
// they touch is the world, the camera or the engine's own console.
static SRWLOCK g_ReplayCmdLock = SRWLOCK_INIT;
static std::vector<std::string> g_ReplayCmds;

void PatchReplayCommand(const std::string& line)
{
	AcquireSRWLockExclusive(&g_ReplayCmdLock);
	if (g_ReplayCmds.size() < 32) g_ReplayCmds.push_back(line);   // a flood is dropped, not queued
	ReleaseSRWLockExclusive(&g_ReplayCmdLock);
}

static void ReplayCommandTick()
{
	std::vector<std::string> cmds;
	AcquireSRWLockExclusive(&g_ReplayCmdLock);
	cmds.swap(g_ReplayCmds);
	ReleaseSRWLockExclusive(&g_ReplayCmdLock);
	if (cmds.empty()) return;

	for (const std::string& line : cmds)
	{
		// REPLAYCMD|<verb>|<argument>
		std::string verb = line, arg;
		const size_t bar = line.find('|');
		if (bar != std::string::npos) { verb = line.substr(0, bar); arg = line.substr(bar + 1); }
		const int n = arg.empty() ? 0 : atoi(arg.c_str());
		// Where the picture is: remembered even before the replay has started.
		if (verb == "overlay") { g_ReplayOverlayWanted = n != 0; continue; }
		if (!ReplayActiveLeaf() && verb != "leave") continue;   // nothing to drive yet

		if (verb == "watch")
		{
			g_ReplayFreeCam = false;
			g_ReplayWatchWanted.clear();
			g_ReplayWantStep = 0;
			g_ReplayWantIndex = n;
		}
		else if (verb == "watchname" && !arg.empty())
		{
			// The launcher asks for a PLAYER, not a slot. Slots shift as the world changes; a name
			// is the same player a minute later, which is what someone clicking a name means.
			// By NAME and nothing else: the roster is rebuilt as the world changes, so an index
			// worked out here can be somebody else by the time it is used - and looking the name up
			// means walking the actor list, which is not safe from here. The camera tick resolves
			// it against a roster it has just rebuilt itself, and keeps trying for a few seconds if
			// they are not in the world yet (just eliminated, or still streaming in).
			g_ReplayFreeCam = false;
			g_ReplayWantIndex = -1;
			g_ReplayWantStep = 0;
			g_ReplayWatchWanted = arg;
			g_ReplayWatchUntil = GetTickCount64() + 8000;
		}
		else if (verb == "next") ReplayStep(1);
		else if (verb == "prev") ReplayStep(-1);
		else if (verb == "pause") { if (!g_ReplayPaused) ReplayPauseToggle(); }
		else if (verb == "play")  { if (g_ReplayPaused) ReplayPauseToggle(); }
		else if (verb == "toggle") ReplayPauseToggle();
		else if (verb == "skip") ReplaySeekBy(n * 1000);
		else if (verb == "seek")
		{
			const int sec = n < 1 ? 1 : n;
			ReplayMarkPosition(sec * 1000);
			g_ReplaySeekWanted = sec;
			RVLog::Line("REPLAY", ("the launcher asked for " + std::to_string(sec) + "s").c_str());
		}
		else if (verb == "speed") ReplaySpeedSet(n <= 0 ? 1.0 : n / 100.0);
		else if (verb == "freecam")
		{
			// Flipped by the camera tick: turning it on and off moves the controller's own pawn
			// around, which is not a thing to do while a jump is rebuilding the world.
			if ((n != 0) != g_ReplayFreeCam) g_ReplayWantFreeCam = true;
		}
		else if (verb == "hud") g_ReplayHudHidden = n == 0;
		else if (verb == "leave") g_ReplayLeaveWanted = true;
		else RVLog::Line("REPLAY", ("the launcher asked for something unknown: " + verb).c_str());
	}
}

// A pause nobody asked for, undone.
//
// The engine pauses the game when its window stops being the active one (bPauseOnLossOfFocus, which
// the launcher also turns off on the command line). A replay window is never the active window -
// it lives inside the launcher - so that pause would stop the recording, and its sound, the moment
// the player clicked anything else. Only a pause the player actually asked for is left alone.
static bool ReplayKeepPlayingLeaf()
{
	__try
	{
		UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!w || !w->PersistentLevel) return false;
		AWorldSettings* ws = w->PersistentLevel->WorldSettings;
		if (!ws || !ws->Pauser) return false;
		ws->Pauser = nullptr;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The logging half, out of the leaf: building a log line builds strings, and a function that has to
// unwind objects cannot hold a __try (C2712).
static void ReplayKeepPlaying()
{
	if (!ReplayKeepPlayingLeaf()) return;
	static bool s_Said = false;
	if (!s_Said)
	{
		s_Said = true;
		RVLog::Line("REPLAY", "the engine paused us for losing focus - carrying on");
	}
}

// THE PANEL'S COPY OF THE HUD.
//
// The launcher learns what a replay is showing over the bridge, which only works on the machine the
// replay is running on. A moderator with the panel on a second screen - or a second PC - has no
// bridge to it, so the window tells the BACKEND the same things once a second and takes back
// whatever the panel has asked of it. Same facts, same commands, one more way in.
//
// On its own thread: this is a blocking HTTP call and the game thread has a frame to draw. The game
// thread leaves a snapshot behind (g_ReplayLiveJson) and never waits for the answer.
static void ReplayLiveWorker()
{
	if (g_ReplayLiveRunning.exchange(true)) return;
	std::thread([]()
	{
		while (ReplayActiveLeaf() || g_ReplayFetching.load())
		{
			Sleep(900);
			// Each string under the lock that guards it: the pass belongs to the fetch (it is
			// written there when the recording is handed over), the payload to the game thread.
			// Reading the pass under the live lock was reading a string somebody else could be
			// assigning - nothing came of it in practice, but it was a race all the same.
			std::string pass, payload;
			AcquireSRWLockShared(&g_ReplayPassLock);
			pass = g_ReplayPass;
			ReleaseSRWLockShared(&g_ReplayPassLock);
			AcquireSRWLockShared(&g_ReplayLiveLock);
			payload = g_ReplayLiveJson;
			ReleaseSRWLockShared(&g_ReplayLiveLock);
			if (pass.empty() || payload.empty()) continue;

			std::wstring host; INTERNET_PORT port = 0; bool secure = false;
			BackendHostPort(host, port, secure);
			const std::wstring wp(pass.begin(), pass.end());
			std::string resp;
			if (!HttpPostJson(host, port, secure, L"/replay/" + wp + L"/live", payload, L"", resp)) continue;

			// "commands":[{"verb":"watchname","arg":"Alice"},...] - the same verbs the launcher
			// sends, handed to the same queue, so there is one way to drive a replay.
			size_t at = resp.find("\"commands\":[");
			while (at != std::string::npos)
			{
				const size_t open = resp.find('{', at);
				if (open == std::string::npos) break;
				const size_t close = resp.find('}', open);
				if (close == std::string::npos) break;
				const std::string one = resp.substr(open, close - open + 1);
				const std::string verb = JsonStringValue(one, "verb", 0);
				const std::string arg = JsonStringValue(one, "arg", 0);
				if (!verb.empty()) PatchReplayCommand(arg.empty() ? verb : verb + "|" + arg);
				at = close + 1;
				if (resp[at] == ']') break;
			}
		}
		g_ReplayLiveRunning = false;
	}).detach();
}

// What the launcher draws. The state goes out a few times a second; the roster only when it has
// actually changed, which is most of the time nothing at all.
static void ReplayTelemetryTick()
{
	static bool s_Sent = false;
	// Whenever a replay is playing - NOT only when the launcher is driving it.
	//
	// This builds what the launcher draws AND what the backend is told, and those are two different
	// audiences: a window opened from the admin panel draws its own HUD over the game (so the
	// launcher is not driving it) but the panel still needs everything posted, which is how its
	// Replay page shows the same HUD on another screen. Tying both to "the launcher is driving"
	// meant the panel's page stayed empty for exactly the case it was built for.
	if (!ReplayActiveLeaf())
	{
		s_Sent = false;
		return;
	}
	static ULONGLONG s_Next = 0;
	const ULONGLONG now = GetTickCount64();
	if (now < s_Next) return;
	s_Next = now + 400;

	// Watching a replay while doing something else is the normal way to watch one.
	if (ReplayViewerMode() && !g_ReplayPaused && now >= g_ReplayQuietUntil) ReplayKeepPlaying();

	// Keep the roster current even when the camera has not moved: somebody is eliminated, somebody
	// drops in, and the launcher's list should say so without waiting for the next camera change.
	// NOT while a jump is landing: this walks every actor in the world, and during a rebuild half of
	// them are not there yet. Reading one of those is an access violation, not a missing name.
	if (!g_ReplayFreeCam && now >= g_ReplayQuietUntil && !g_ReplaySeeking.load() && ReplayWorldReady())
	{
		static ULONGLONG s_Roster = 0;
		if (now - s_Roster > 1000)
		{
			s_Roster = now;
			ReplayBuildRosterLeaf(ASheikCharacter::StaticClass());
		}
	}

	AcquireSRWLockShared(&g_ReplayPassLock);
	const std::string id = g_ReplayMatchId, mode = g_ReplayModeName;
	ReleaseSRWLockShared(&g_ReplayPassLock);

	char line[420];
	_snprintf_s(line, sizeof(line), _TRUNCATE, "REPLAYSTATE|%d|%d|%d|%d|%d|%d|%s|%s|%s|%lld|%d",
		ReplayPositionMs() / 1000, g_ReplayLenMs / 1000, g_ReplayPaused ? 1 : 0,
		(int)(g_ReplaySpeed * 100 + 0.5), g_ReplayFreeCam ? 1 : 0, g_ReplayIndex,
		id.c_str(), mode.c_str(),
		g_ReplayWatchedName[0] ? g_ReplayWatchedName : "", (long long)g_ReplayWatchedAccount,
		(g_ReplaySeeking.load() || g_ReplaySeekWanted.load() > 0) ? 1 : 0);
	Bridge::Send(line);

	// One field per player, so the launcher splits the line it already splits on '|'.
	std::string roster = "REPLAYROSTER";
	for (size_t i = 0; i < g_ReplayRoster.size() && i < 100; i++)
	{
		const ReplayRosterEntry& e = g_ReplayRoster[i];
		roster += "|" + std::to_string(i) + "~" + e.name + "~" + std::to_string(e.accountId) + "~" +
			std::to_string(e.place) + "~" + (e.hasBody ? "1" : "0") + "~" + (e.bot ? "1" : "0");
	}
	static std::string s_LastRoster;
	if (!s_Sent || roster != s_LastRoster)
	{
		s_Sent = true;
		s_LastRoster = roster;
		Bridge::Send(roster);
	}

	// Everything about the player on camera: the launcher draws the spectator HUD from it.
	if (!g_ReplayFreeCam && g_ReplayWatched && now >= g_ReplayQuietUntil && !g_ReplaySeeking.load())
	{
		static UClass* s_PsCommon = nullptr;
		if (!s_PsCommon) s_PsCommon = ASheikPlayerStateCommon::StaticClass();   // builds a string: never in a __try
		ReplayGearRaw raw;
		APlayerState* ps = ReplayPawnStateLeaf((APawn*)g_ReplayWatched);
		if (ReplayReadGearLeaf(g_ReplayWatched, ps, s_PsCommon, &raw))
		{
			std::string gear = "REPLAYGEAR|" + std::string(g_ReplayWatchedName);
			char nums[220];
			_snprintf_s(nums, sizeof(nums), _TRUNCATE, "|%.0f|%.0f|%.0f|%.0f|%.0f|%.0f|%d|%d|%d|%d|%d|%.0f|%.0f|%.0f",
				raw.hp, raw.hpMax, raw.st, raw.stMax, raw.fame, raw.fameMax, raw.perkLvl,
				raw.dbno ? 1 : 0, raw.dead ? 1 : 0, raw.inRing ? 1 : 0, raw.star ? 1 : 0,
				raw.arms, raw.core, raw.legs);
			gear += nums;
			gear += "|" + ReplayClassName(raw.hand);
			for (int sl = 0; sl < 4; sl++)
				gear += "|" + ReplayClassName(raw.slot[sl]) + "~" + std::to_string(raw.slot[sl] ? raw.dur[sl] : 0);
			gear += "|";
			for (int i = 0; i < raw.perkN; i++) { if (i) gear += ";"; gear += ReplayClassName(raw.perks[i]); }
			for (int i = 0; i < 2; i++)
				gear += "|" + ReplayClassName(raw.special[i]) + "~" + std::to_string(raw.special[i] ? raw.tier[i] : 0);
			Bridge::Send(gear);
		}
	}

	// The same facts again, as JSON, for the backend - which is how the admin panel shows this HUD
	// on another screen (or another PC). Built here on the game thread; a worker posts it.
	{
		std::string js = "{\"state\":{\"pos\":" + std::to_string(ReplayPositionMs() / 1000)
			+ ",\"len\":" + std::to_string(g_ReplayLenMs / 1000)
			+ ",\"paused\":" + (g_ReplayPaused ? "true" : "false")
			+ ",\"speed\":" + std::to_string((int)(g_ReplaySpeed * 100 + 0.5))
			+ ",\"freecam\":" + (g_ReplayFreeCam ? "true" : "false")
			+ ",\"index\":" + std::to_string(g_ReplayIndex)
			+ ",\"watching\":\"" + std::string(g_ReplayWatchedName) + "\""
			// The panel greys its timeline and its player list while a jump is landing, the same way
			// the launcher does - which is most of what stops somebody asking for ten more.
			+ ",\"seeking\":" + ((g_ReplaySeeking.load() || g_ReplaySeekWanted.load() > 0) ? "true" : "false")
			+ ",\"match\":\"" + id + "\",\"mode\":\"" + mode + "\"}";
		js += ",\"roster\":[";
		for (size_t i = 0; i < g_ReplayRoster.size() && i < 100; i++)
		{
			const ReplayRosterEntry& e = g_ReplayRoster[i];
			if (i) js += ",";
			js += "{\"i\":" + std::to_string(i) + ",\"name\":\"" + e.name + "\",\"place\":" + std::to_string(e.place)
				+ ",\"inWorld\":" + (e.hasBody ? "true" : "false") + ",\"bot\":" + (e.bot ? "true" : "false") + "}";
		}
		js += "]";
		// ...and everything the HUD shows about the player on camera, so the panel can draw the same
		// thing the launcher does rather than a thinner version of it.
		if (!g_ReplayFreeCam && g_ReplayWatched && now >= g_ReplayQuietUntil && !g_ReplaySeeking.load())
		{
			static UClass* s_PsCommonLive = nullptr;
			if (!s_PsCommonLive) s_PsCommonLive = ASheikPlayerStateCommon::StaticClass();
			ReplayGearRaw raw;
			APlayerState* ps = ReplayPawnStateLeaf((APawn*)g_ReplayWatched);
			if (ReplayReadGearLeaf(g_ReplayWatched, ps, s_PsCommonLive, &raw))
			{
				char g[420];
				_snprintf_s(g, sizeof(g), _TRUNCATE,
					",\"gear\":{\"name\":\"%s\",\"hp\":%.0f,\"hpMax\":%.0f,\"st\":%.0f,\"stMax\":%.0f,"
					"\"fame\":%.0f,\"fameMax\":%.0f,\"perkLevel\":%d,\"down\":%s,\"out\":%s,\"ring\":%s,\"star\":%s,"
					"\"arms\":%.0f,\"core\":%.0f,\"legs\":%.0f,\"hand\":\"%s\"",
					g_ReplayWatchedName, raw.hp, raw.hpMax, raw.st, raw.stMax, raw.fame, raw.fameMax, raw.perkLvl,
					raw.dbno ? "true" : "false", raw.dead ? "true" : "false", raw.inRing ? "true" : "false",
					raw.star ? "true" : "false", raw.arms, raw.core, raw.legs, ReplayClassName(raw.hand).c_str());
				js += g;
				js += ",\"pockets\":[";
				for (int sl = 0; sl < 4; sl++)
				{
					if (sl) js += ",";
					js += "{\"item\":\"" + ReplayClassName(raw.slot[sl]) + "\",\"left\":"
						+ std::to_string(raw.slot[sl] ? raw.dur[sl] : 0) + "}";
				}
				js += "],\"perks\":[";
				for (int i = 0; i < raw.perkN; i++)
				{
					if (i) js += ",";
					js += "\"" + ReplayClassName(raw.perks[i]) + "\"";
				}
				js += "],\"specials\":[";
				for (int i = 0; i < 2; i++)
				{
					if (i) js += ",";
					js += "{\"move\":\"" + ReplayClassName(raw.special[i]) + "\",\"tier\":"
						+ std::to_string(raw.special[i] ? raw.tier[i] : 0) + "}";
				}
				js += "]}";
			}
		}
		js += "}";
		AcquireSRWLockExclusive(&g_ReplayLiveLock);
		g_ReplayLiveJson.swap(js);
		ReleaseSRWLockExclusive(&g_ReplayLiveLock);
		ReplayLiveWorker();   // starts once; returns immediately while it is running
	}

	// The KO feed: whatever the knockout events named, plus anyone whose state changed without one.
	{
		static std::map<std::string, int> s_State;
		const int atSec = ReplayPositionMs() / 1000;
		if (now >= g_ReplayQuietUntil && !g_ReplaySeeking.load())
			for (const ReplayRosterEntry& e : g_ReplayRoster)
			{
				if (!e.hasBody || !e.pawn) continue;
				const int st = ReplayDownOutLeaf(e.pawn);
				if (st < 0) continue;
				auto it = s_State.find(e.name);
				const int was = it == s_State.end() ? -1 : it->second;
				s_State[e.name] = st;
				if (was < 0 || st <= was) continue;
				std::string by;
				AcquireSRWLockExclusive(&g_ReplayKoLock);
				auto at = g_ReplayLastAttacker.find(e.name);
				if (at != g_ReplayLastAttacker.end() && now - at->second.second < 8000) by = at->second.first;
				ReleaseSRWLockExclusive(&g_ReplayKoLock);
				ReplayKoNote(e.name, by, st == 2 ? "knocked out" : "knocked down", atSec);
			}
		std::vector<ReplayKo> out;
		AcquireSRWLockExclusive(&g_ReplayKoLock);
		out.swap(g_ReplayKoPending);
		ReleaseSRWLockExclusive(&g_ReplayKoLock);
		for (const ReplayKo& k : out)
			Bridge::Send("REPLAYKO|" + std::to_string(k.atSec) + "|" + k.victim + "|" + k.by + "|" + k.how);
	}
}

static void ReplayKeysTick()
{
	static ReplayKey kLeft, kRight, kPause, kBack, kFwd, kSlower, kFaster, kReport, kFree, kHide;
	static ReplayKey pLeft, pRight, pPause, pBack, pFwd, pSpeed, pReport, pFree;
	if (!ReplayActiveLeaf()) return;
	HWND fg = GetForegroundWindow();
	DWORD pid = 0;
	if (fg) GetWindowThreadProcessId(fg, &pid);
	if (pid != GetCurrentProcessId())
	{
		// A replay window can be living INSIDE the launcher - its window made a child of the
		// launcher's, so the recording plays in the page instead of a window of its own. The
		// foreground window is then the launcher's, not ours, but the keys are still meant for the
		// replay: accept them while our window is somewhere in that window's tree.
		bool ours = false;
		if (ReplayViewerMode() && fg)
		{
			HWND w = g_SpecWndShared;
			if (!w) w = GetActiveWindow();
			for (HWND up = w; up; up = GetParent(up)) if (up == fg) { ours = true; break; }
		}
		if (!ours) return;   // not our window - leave the keyboard alone
	}

	const WORD pad = ReplayPadButtons();
	auto held = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
	// Anything pressed brings the control list back for a while.
	{
		static const int watched[] = { VK_LEFT, VK_RIGHT, 'E', 'Q', VK_SPACE, VK_OEM_4, VK_OEM_6,
			VK_OEM_COMMA, VK_OEM_PERIOD, 'F', 'C', 'R', 'H' };
		for (int vk : watched) if (held(vk)) { g_ReplayKeyAt = GetTickCount64(); break; }
		if (pad) g_ReplayKeyAt = GetTickCount64();
	}
	auto padHeld = [pad](WORD mask) { return (pad & mask) != 0; };
	// Both sides are always asked, never short-circuited: a key whose state is skipped for a tick
	// looks like a fresh press on the next one, which would step twice for one button.
	auto either = [](bool a, bool b) { return a || b; };

	// who the camera is on
	// E / Q as well as the arrows, which is what the on-screen control list shows.
	if (either(kRight.Fired(held(VK_RIGHT) || held('E'), true), pRight.Fired(padHeld(XINPUT_GAMEPAD_DPAD_RIGHT), true))) ReplayStep(1);
	if (either(kLeft.Fired(held(VK_LEFT) || held('Q'), true), pLeft.Fired(padHeld(XINPUT_GAMEPAD_DPAD_LEFT), true))) ReplayStep(-1);
	// play / pause
	if (either(kPause.Fired(held(VK_SPACE), false), pPause.Fired(padHeld(XINPUT_GAMEPAD_DPAD_UP), false))) ReplayPauseToggle();
	// 10 seconds either way
	if (either(kBack.Fired(held(VK_OEM_4), true), pBack.Fired(padHeld(XINPUT_GAMEPAD_LEFT_SHOULDER), true))) ReplaySeekBy(-10000);
	if (either(kFwd.Fired(held(VK_OEM_6), true), pFwd.Fired(padHeld(XINPUT_GAMEPAD_RIGHT_SHOULDER), true))) ReplaySeekBy(10000);
	// speed
	if (kSlower.Fired(held(VK_OEM_COMMA), true)) ReplaySpeedStep(-1, false);
	if (kFaster.Fired(held(VK_OEM_PERIOD), true)) ReplaySpeedStep(1, false);
	if (pSpeed.Fired(padHeld(XINPUT_GAMEPAD_DPAD_DOWN), false)) ReplaySpeedStep(1, true);
	// our own camera, the way a live spectator flies around, and back onto a player
	if (either(kFree.Fired(held('F') || held('C'), false), pFree.Fired(padHeld(XINPUT_GAMEPAD_X), false))) ReplayFreeCamToggle();
	// Hide HUD: our own panel only - the game's HUD belongs to whoever is being watched.
	if (kHide.Fired(held('H'), false))
	{
		g_ReplayHudHidden = !g_ReplayHudHidden;
		RVLog::Line("REPLAY", g_ReplayHudHidden ? "replay HUD hidden" : "replay HUD shown");
	}
	// report / leave
	if (either(kReport.Fired(held('R'), false), pReport.Fired(padHeld(XINPUT_GAMEPAD_Y), false))) ReplayReportWatched();
	// Escape and pad B are the GAME's, in a replay exactly as in a live match: they bring up the
	// native settings / pause menu, and its own "Leave match" ends the replay (caught in
	// PatchProcessEvent). Nothing of ours is bound to them, and nothing of ours swallows them. If
	// that menu does not come up in a replay, the fix belongs in why the game is not opening it -
	// not in us teaching Escape a second meaning.
}

// Called every tick. Puts the camera on somebody once the replay has a settled roster, and moves it
// on when whoever it was watching leaves the world.
//
// Seeking is the dangerous moment: "demoscrub"/"demo.GotoTimeInSeconds" closes the demo connection
// and rebuilds the world from a checkpoint, so for a moment there are no actors and then there are
// half-built ones. Pointing a camera at one of those crashes the game inside its own camera code
// (access violation at +0x114, no Client.dll frames). So any time the roster empties out, nothing is
// touched until it has been there again for a short while.
static void ReplayCameraTick()
{
	if (!ReplayActiveLeaf())
	{
		if (g_ReplayAttached) { g_ReplayAttached = false; g_ReplayIndex = 0; g_ReplayWatched = nullptr; }
		g_ReplayQuietUntil = 0;
		return;
	}
	const ULONGLONG nowMs = GetTickCount64();
	// NOT before the jump below: dragging the timeline has to work while they are flying their own
	// camera too, and a jump is the engine's business, not the camera's.
	// The moment a report pointed at. Done here because it needs the replay to be running, and a
	// seek rebuilds the world - the quiet window below then keeps the camera off it until it settles.
	// Hold anything they asked for while the last jump is still landing - the value stays, so the
	// last place they dragged to is where they end up.
	//
	// "Still landing" is two things, and both have to pass before another jump may go out: a short
	// floor (the engine has only just been told), and then the world being back - a character the
	// camera is actually on. Dragging the timeline therefore costs one jump per settle, however fast
	// the dragging is, and a second demoscrub can never reach the engine mid-rebuild.
	//
	// It only holds the JUMP. The rest of this tick has to keep running, because it is what puts the
	// camera back on a player - and that is the very thing being waited for. (Returning here instead
	// waited for something it had just skipped: one jump went out, nothing re-attached, and the
	// timeline sat dead until the 12 s backstop let it go.)
	bool jumpAllowed = true;
	if (g_ReplaySeekSettling.load())
	{
		const bool floorPassed = nowMs >= g_ReplaySeekReadyAt;
		const bool backOnSomebody = g_ReplayAttached && g_ReplayWatched != nullptr;
		// A backstop for the honest case: late in a match the recording can have nobody left to
		// show, and waiting for a body that will never come would wedge the timeline for good.
		const bool wedged = nowMs - g_ReplaySeekSettleFrom > 12000;
		if (floorPassed && (backOnSomebody || wedged))
		{
			if (wedged && !backOnSomebody)
				RVLog::Line("REPLAY", "the jump never put anybody on camera - letting the timeline move again");
			g_ReplaySeekSettling = false;
		}
		else jumpAllowed = false;
		// What the launcher and the panel grey out: a jump is in flight until the world is back.
		g_ReplaySeeking = !backOnSomebody || g_ReplaySeekWanted.load() > 0;
	}
	// The restart's own second step: the demo was stopped last tick, play it again now. From here
	// the ordinary start path takes over (demoplay, then its 4 s and the session's first scrub).
	if (g_ReplayRestartPlayAt && nowMs >= g_ReplayRestartPlayAt)
	{
		g_ReplayRestartPlayAt = 0;
		g_ReplayReady = true;            // ReplayPlaybackTick issues demoplay on the next tick
		return;
	}

	// STEP TWO, a tick later: the world may go now.
	if (g_ReplayScrubTo > 0 && nowMs >= g_ReplayScrubAt)
	{
		const int to = g_ReplayScrubTo;
		g_ReplayScrubTo = 0;
		++t_RVOwnCall;
		PatchExecuteConsoleCmd((L"demoscrub " + std::to_wstring(to)).c_str());
		--t_RVOwnCall;
		g_ReplayScrubsDone++;
		RVLog::Line("REPLAY", ("jumped to " + std::to_string(to) + "s - the world is being rebuilt").c_str());
		ReplayMarkPosition(to * 1000);
		QuietOurTicksFor(2500);
		g_ReplayQuietUntil = nowMs + 3000;
		g_ReplaySeekReadyAt = nowMs + 2500;
		g_ReplaySeekSettleFrom = nowMs;
		g_ReplaySeekSettling = true;
		g_ReplayBodiesSeen = -1;
		g_ReplayBodiesSince = nowMs;
		g_ReplaySeeking = true;
		return;
	}
	// A restart is already on its way and playback has not come back yet: only change where it is
	// aiming. Once demoplay has gone out, g_ReplayRestartTo is cleared and the wanted position is an
	// ordinary first scrub again.
	if (g_ReplayRestartTo.load() > 0)
	{
		const int moved = g_ReplaySeekWanted.exchange(0);
		if (moved > 0)
		{
			g_ReplayRestartTo = moved;
			g_ReplaySeekMs = moved * 1000;   // read by the start path once playback is up
		}
		g_ReplaySeeking = true;
		return;
	}
	const int seekTo = (jumpAllowed && g_ReplayScrubTo == 0) ? g_ReplaySeekWanted.exchange(0) : 0;
	if (seekTo > 0 && g_ReplayScrubsDone >= 1)
	{
		// This session has had its one scrub. Play the recording again and let the start path do the
		// jump - that is the first scrub of the new session, which is the safe one.
		AcquireSRWLockExclusive(&g_ReplayPassLock);
		const std::string demo = g_ReplayDemoName;
		if (!demo.empty()) g_ReplayStartedName = demo;
		ReleaseSRWLockExclusive(&g_ReplayPassLock);
		if (!demo.empty())
		{
			{
				static UGameplayStatics* s_AgainGs = nullptr;
				UWorld* aw = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
				if (!s_AgainGs) s_AgainGs = UObject::FindObject<UGameplayStatics>();
				APlayerController* apc = (s_AgainGs && aw) ? s_AgainGs->GetPlayerController(aw, 0) : nullptr;
				ReplayParkCameraLeaf(apc);
			}
			g_ReplayAttached = false;
			g_ReplayWatched = nullptr;
			g_SpecBorrowed = nullptr;
			g_SpecPc = nullptr;
			SpectatorHud::SetRealHud(false);
			// Stay on the same player across the restart: it is a jump to them, not away from them.
			if (g_ReplayWatchedName[0]) g_ReplayWatchWanted = g_ReplayWatchedName;
			g_ReplaySeekMs = seekTo * 1000;
			g_ReplayRestartTo = seekTo;
			// "demoplay" straight on top of the demo that is playing. NOT demostop first: stopping
			// the demo and then travelling is the one thing this build will not forgive (it is why
			// leaving a replay goes through ReplayLeaveTick), and it crashed the window on the spot
			// here too. demoplay by itself survived every jump of a six-jump test.
			g_ReplayRestartPlayAt = nowMs + 120;
			g_ReplaySeeking = true;
			g_ReplaySeekSettling = true;
			g_ReplaySeekSettleFrom = nowMs;
			g_ReplaySeekReadyAt = nowMs + 9000;   // demoplay, then its own 4 s before the scrub
			g_ReplayBodiesSeen = -1;
			g_ReplayBodiesSince = nowMs;
			QuietOurTicksFor(2500);
			g_ReplayQuietUntil = nowMs + 3000;
			RVLog::Line("REPLAY", ("jumping to " + std::to_string(seekTo)
				+ "s - playing the recording again (one scrub per playback)").c_str());
			return;
		}
	}
	if (seekTo > 0)
	{
		// STEP ONE: let the character go, and leave the engine a tick to finish doing so.
		{
			static UGameplayStatics* s_SeekGs = nullptr;
			UWorld* sw = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
			if (!s_SeekGs) s_SeekGs = UObject::FindObject<UGameplayStatics>();
			APlayerController* spc = (s_SeekGs && sw) ? s_SeekGs->GetPlayerController(sw, 0) : nullptr;
			ReplayParkCameraLeaf(spc);
		}
		g_ReplayAttached = false;
		g_ReplayWatched = nullptr;
		g_SpecBorrowed = nullptr;
		g_SpecPc = nullptr;
		SpectatorHud::SetRealHud(false);
		g_ReplayScrubTo = seekTo;
		g_ReplayScrubAt = nowMs + 120;      // the next tick or two - not this frame
		g_ReplaySeeking = true;
		QuietOurTicksFor(400);              // nothing of ours reads the world in between either
		return;
	}
	if (nowMs < g_ReplayQuietUntil) return;            // the world is being rebuilt - hands off
	g_ReplaySeeking = false;
	if (g_ReplayFreeCam) return;   // flying our own camera: the view is theirs to move, not ours to grab
	static ULONGLONG s_LastTarget = 0;
	if (nowMs - s_LastTarget < 300) return;            // never more than a few times a second

	// Just after a jump: let the world prove it has stopped changing before the camera goes anywhere.
	// Once the camera is on somebody this has done its job and stands down.
	if (g_ReplaySeekSettleFrom && nowMs - g_ReplaySeekSettleFrom < 8000
		&& !(g_ReplayAttached && g_ReplayWatched))
	{
		static UClass* s_StableCls = nullptr;
		if (!s_StableCls) s_StableCls = ASheikCharacter::StaticClass();   // builds a string: not in a __try
		const int bodies = ReplayBodiesNow(s_StableCls);
		{
			// Said once per jump, and only if the wait is actually holding anything up: a replay
			// that comes straight back says nothing, and one that does not says why.
			static ULONGLONG s_Said = 0;
			if (nowMs - g_ReplaySeekSettleFrom > 2000 && nowMs - s_Said > 2000)
			{
				s_Said = nowMs;
				RVLog::Line("REPLAY", ("settling after the jump: world "
					+ std::string(ReplayWorldReady() ? "ready" : "NOT ready") + ", "
					+ std::to_string(bodies) + " bodies, "
					+ std::to_string((nowMs - g_ReplaySeekSettleFrom) / 1000) + "s in").c_str());
			}
		}
		if (bodies <= 0 || bodies != g_ReplayBodiesSeen)
		{
			g_ReplayBodiesSeen = bodies;
			g_ReplayBodiesSince = nowMs;
			s_LastTarget = nowMs;
			return;
		}
		if (nowMs - g_ReplayBodiesSince < 900) { s_LastTarget = nowMs; return; }
	}

	// What the launcher or the panel asked for while the world was busy. Done here, where the world
	// is whole, and never where the request came in.
	if (g_ReplayWantFreeCam.exchange(false))
	{
		s_LastTarget = nowMs;
		ReplayFreeCamToggle();
		return;
	}
	{
		const int wantIdx = g_ReplayWantIndex.exchange(-1);
		const int wantStep = g_ReplayWantStep.exchange(0);
		if (wantIdx >= 0 || wantStep != 0)
		{
			s_LastTarget = nowMs;
			const int to = wantIdx >= 0 ? wantIdx : g_ReplayIndex + wantStep;
			ReplayViewIndex(to, wantStep < 0 ? -1 : 1);
			return;
		}
	}

	if (!g_ReplayAttached)
	{
		// Keep looking until somebody is there. A replay opens on an empty world for a moment while
		// it streams in, and after every seek - giving up then is what leaves it on the island.
		s_LastTarget = nowMs;
		ReplayViewIndex(0, 1);
		return;
	}
	// Attached, but to somebody we were not asked for: keep looking for the named player until the
	// window closes (ReplayViewIndex clears the name the moment it finds them).
	if (!g_ReplayWatchWanted.empty())
	{
		if (nowMs >= g_ReplayWatchUntil)
		{
			RVLog::Line("REPLAY", ("never found " + g_ReplayWatchWanted + " in this replay - staying where we are").c_str());
			g_ReplayWatchWanted.clear();
		}
		else
		{
			s_LastTarget = nowMs;
			ReplayViewIndex(g_ReplayIndex, 1);
			return;
		}
	}
	// The player on camera was knocked out (or their body left the world): don't cut to whoever is
	// next in the list - stay where it happened and follow the nearest player still standing. That
	// is the fight, and usually the person who just won it.
	const bool gone = g_ReplayWatched && !ReplayUsablePawnLeaf((APawn*)g_ReplayWatched);
	const bool out = g_ReplayWatched && !gone && ReplayDownOutLeaf(g_ReplayWatched) == 2;
	if (gone || out)
	{
		s_LastTarget = nowMs;
		FVector where{};
		const bool haveWhere = !gone && ReplayActorPosLeaf(g_ReplayWatched, &where);
		AActor* was = g_ReplayWatched;
		const std::string wasName = g_ReplayWatchedName[0] ? g_ReplayWatchedName : "the player";
		g_ReplayWatched = nullptr;
		int next = -1;
		if (haveWhere)
		{
			ReplayBuildRosterLeaf(ASheikCharacter::StaticClass());   // fresh: somebody just went out
			next = ReplayNearestLeaf(where, was);
		}
		if (next >= 0)
		{
			RVLog::Line("REPLAY", (wasName + " is out - following the nearest player still standing").c_str());
			ReplayViewIndex(next, 1);
		}
		else
			ReplayViewIndex(g_ReplayIndex, 1);
	}
}

// True once the replay has had somebody to look at for long enough to be worth building the HUD on.
static bool ReplayCameraSettled()
{
	return g_ReplayAttached && GetTickCount64() >= g_ReplayQuietUntil;
}

static void SpecKeysTick()
{
	static bool s_R = false, s_L = false;
	// A replay has its own keys (ReplayKeysTick) - this is live spectate only.
	if (!g_SpecPc || ReplayActiveLeaf()) { s_R = s_L = false; return; }
	HWND fg = GetForegroundWindow();
	DWORD pid = 0;
	if (fg) GetWindowThreadProcessId(fg, &pid);
	const bool focus = pid == GetCurrentProcessId();
	const bool r = focus && (GetAsyncKeyState(VK_RIGHT) & 0x8000), l = focus && (GetAsyncKeyState(VK_LEFT) & 0x8000);
	if (r && !s_R) SpecKeysLeaf(1);
	if (l && !s_L) SpecKeysLeaf(-1);
	s_R = r; s_L = l;
}
static bool RebuildBorrowedHudLeaf(APlayerController* pc)
{
	__try
	{
		APawn* t = (APawn*)g_SpecBorrowed;
		// ClientRestart with the SAME character doesn't rebuild every part of the HUD (a pocket could stay
		// old until the next switch). So this does exactly what a switch does: another character in the
		// match for an instant, then the watched one again - same frame, nothing sent for either.
		APawn* other = nullptr;
		UWorld* world = UWorld::GWorld[0];
		AGameStateBase* gs = world ? world->GameState : nullptr;
		for (int32_t i = 0; gs && i < gs->PlayerArray.Count() && !other; i++)
		{
			APlayerState* ps = gs->PlayerArray[i];
			APawn* p = ps ? *(APawn**)((uint8_t*)ps + 0x280) : nullptr;   // APlayerState::PawnPrivate
			if (p && p != t && p->IsA(ACharacter::StaticClass()) && !(p->Flags & 0x60000000)) other = p;
		}
		if (other)
		{
			pc->ClientRestart(other);
			other->DisableInput(pc);
			other->Controller = nullptr;   // not ours: released right away
		}
		else
		{
			*(APawn**)((uint8_t*)pc + 0x250) = nullptr;   // AController::Pawn
			pc->AcknowledgedPawn = nullptr;
		}
		pc->ClientRestart(t);
		t->DisableInput(pc);
		pc->SetIgnoreMoveInput(true);
		pc->SetIgnoreLookInput(true);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Teammates in the game's own HUD while spectating (team modes). The teammate container builds from the
// viewer's own player state - a spectator has no team, so it stayed empty. Here (spectator's game only):
// the watched player's team id is copied onto the spectator's player state (AIGPlayerState::TeamID, 0x38C,
// plain data), the live WBP_Sheik_TeammateInfoContainer is pointed at the watched player's state
// (CurrentPlayerState 0x438) and told to rebuild (its own Handle on Team Info Updated + UpdateTeammateHUDInfo).
// Nothing is sent to the server.
static bool SpecCopyTeamLeaf(APlayerController* pc, AActor* watched, APlayerState** outPs)
{
	__try
	{
		*outPs = nullptr;
		if (!pc || !pc->PlayerState || !watched) return false;
		APlayerState* wps = *(APlayerState**)((uint8_t*)watched + 0x240);   // APawn::PlayerState
		if (!wps) return false;
		*outPs = wps;
		uint8_t* dst = (uint8_t*)pc->PlayerState + 0x38C;
		const uint8_t* src = (const uint8_t*)wps + 0x38C;
		if (memcmp(dst, src, 16) == 0) return false;
		memcpy(dst, src, 16);
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { *outPs = nullptr; return false; }
}
static void TeamContainerLeaf(UObject* w, APlayerState* wps, UFunction* teamUpd, UFunction* hudUpd)
{
	__try
	{
		*(APlayerState**)((uint8_t*)w + 0x438) = wps;   // CurrentPlayerState
		uint8_t p[16] = {};
		if (teamUpd) w->ProcessEvent(teamUpd, p);
		if (hudUpd) w->ProcessEvent(hudUpd, p);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}
static void SpecTeamHudTick(APlayerController* pc, bool force)
{
	static ULONGLONG s_Next = 0;
	const ULONGLONG now = GetTickCount64();
	APlayerState* wps = nullptr;
	const bool changed = SpecCopyTeamLeaf(pc, g_SpecBorrowed, &wps);
	if (!wps || (!changed && !force && now < s_Next)) return;
	s_Next = now + 3000;
	static UClass* s_Cls = nullptr;
	static UFunction* s_TeamUpd = nullptr;
	static UFunction* s_HudUpd = nullptr;
	if (!s_Cls) s_Cls = UObject::FindClass("WidgetBlueprintGeneratedClass WBP_Sheik_TeammateInfoContainer.WBP_Sheik_TeammateInfoContainer_C");
	if (!s_TeamUpd) s_TeamUpd = UObject::FindObject<UFunction>("Function WBP_Sheik_TeammateInfoContainer.WBP_Sheik_TeammateInfoContainer_C.Handle on Team Info Updated");
	if (!s_HudUpd) s_HudUpd = UObject::FindObject<UFunction>("Function WBP_Sheik_TeammateInfoContainer.WBP_Sheik_TeammateInfoContainer_C.UpdateTeammateHUDInfo");
	if (!s_Cls) return;
	const int32_t count = SpecObjectCount();
	for (int32_t i = 0; i < count; i++)
	{
		UObject* o = SpecObjectAtLeaf(i, s_Cls);
		if (!o || (o->Flags & kSpecNotALiveWidget) || SpecIsTemplateLeaf(o)) continue;
		TeamContainerLeaf(o, wps, s_TeamUpd, s_HudUpd);
	}
}
// Spectator: no clicks into the game. The watched character's own input is off (BorrowWatchedLeaf), but
// attacks are bound on the game's player-controller input, so a click still started moves on the spectator's
// screen. While spectating, the game window drops mouse buttons / wheel (and raw mouse input - mouse look is
// ignored for a spectator anyway) whenever the mouse cursor is hidden, i.e. in play. With the cursor
// showing (Esc menu, any other menu) clicks work as normal. Keys are untouched (Left / Right switch players).
static WNDPROC g_SpecPrevWndProc = nullptr;
static HWND g_SpecWnd = nullptr;
HWND g_SpecWndShared = nullptr;   // the same handle, for the code above that needs it
static std::atomic<bool> g_SpecBlockClicks{ false };
// A click on the replay's timeline bar: turn where they clicked into a time and jump there. Taken
// in the game's own window procedure because the overlay is click-through on purpose - it must never
// steal input from the game - so the click arrives here, not there.
// Is the replay HUD on screen right now? (The window procedure runs on the UI thread, so this has
// to be a plain read of flags the game thread sets - nothing here touches a UObject.)
static bool ReplayHudUp()
{
	return g_ReplayPanelUp && !g_ReplayHudHidden;
}

// Unused for now, and kept deliberately: turning a click into a seek is the right behaviour, it just
// has to arrive through the game's own UI instead of us hijacking its window procedure.
static bool ReplayMouseSeek(LPARAM l)
{
	if (!g_ReplayHudHidden && g_ReplayPanelUp)
	{
		const int x = (int)(short)LOWORD(l), y = (int)(short)HIWORD(l);
		double frac = 0;
		if (SpectatorHud::ReplayTimelineHit(x, y, &frac) && g_ReplayLenMs > 0)
		{
			int sec = (int)(frac * (g_ReplayLenMs / 1000));
			if (sec < 1) sec = 1;
			ReplayMarkPosition(sec * 1000);
			g_ReplaySeekWanted = sec;
			static ULONGLONG s_Said = 0;
			const ULONGLONG nowMs = GetTickCount64();
			if (nowMs - s_Said > 1000)
			{
				s_Said = nowMs;
				RVLog::Line("REPLAY", ("timeline clicked - jumping to " + std::to_string(sec) + "s").c_str());
			}
			return true;
		}
	}
	return false;
}

static LRESULT CALLBACK SpecWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
	if (VoiceControls::HandleWindowMessage(m, w, l))
		return m == WM_INPUT ? DefWindowProcW(h, m, w, l) : 0;
	// A REPLAY DOES NOT STOP BECAUSE YOU LOOKED AT SOMETHING ELSE.
	//
	// The engine takes WM_ACTIVATEAPP(false) as "this game is in the background" and turns the sound
	// down to the unfocused volume - and, on this build, pauses the game outright. For a recording
	// playing inside the launcher that fires constantly: the window is never the active one, and the
	// moment the player clicks another app or presses the Windows key the match goes silent. So in a
	// replay window the message simply never reaches the game. (Only there: a real match still
	// behaves exactly as the player expects when they alt-tab away from it.)
	if (m == WM_ACTIVATEAPP && w == FALSE && ReplayViewerMode())
	{
		static bool s_Said = false;
		if (!s_Said) { s_Said = true; RVLog::Line("REPLAY", "kept playing while the launcher is not the active window"); }
		return 0;
	}
	// A replay owns the mouse over the game window. The game hides the cursor while you play, so
	// without this there is nothing to aim at the timeline with - WM_SETCURSOR is the way to put one
	// back without fighting the ShowCursor counter the game keeps changing.
	// NOTHING of the replay's own happens here any more. Taking over the game's window procedure and
	// pushing its cursor counter around is reaching into the engine from outside, and every version of
	// it ended the same way - a crash. The replay's controls are keys, which we only read, and its
	// overlay is a separate layered window that never touches the game. Clicking the timeline comes
	// back when it can arrive through the game's OWN spectator UI (see ReplayUiCensusOnce).
	if (g_SpecBlockClicks.load(std::memory_order_relaxed))
	{
		const bool button = (m >= WM_LBUTTONDOWN && m <= WM_MBUTTONDBLCLK) || (m >= WM_XBUTTONDOWN && m <= WM_XBUTTONDBLCLK) ||
			m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL;
		bool rawMouse = false;
		if (m == WM_INPUT)
		{
			RAWINPUTHEADER hdr{};
			UINT sz = sizeof(hdr);
			rawMouse = GetRawInputData((HRAWINPUT)l, RID_HEADER, &hdr, &sz, sizeof(RAWINPUTHEADER)) == sizeof(hdr) && hdr.dwType == RIM_TYPEMOUSE;
		}
		if (button || rawMouse)
		{
			CURSORINFO ci{ sizeof(ci) };
			if (GetCursorInfo(&ci) && !(ci.flags & CURSOR_SHOWING))
				return m == WM_INPUT ? DefWindowProcW(h, m, w, l) : 0;   // WM_INPUT must still be cleaned up
		}
	}
	return CallWindowProcW(g_SpecPrevWndProc, h, m, w, l);
}
// A replay window says in its title which match it is showing, so it is never a guessing game which
// window is the game and which is the recording - the taskbar says it too. The engine titles the
// window itself when it is created and again when the display mode changes, so this keeps putting
// it back rather than setting it once.
static BOOL CALLBACK SpecFindGameWindow(HWND h, LPARAM out);   // defined with the window hook below

static void ReplayWindowTitleTick()
{
	if (!ReplayViewerMode()) return;
	static ULONGLONG s_Next = 0;
	const ULONGLONG now = GetTickCount64();
	if (now < s_Next) return;
	s_Next = now + 2000;

	HWND h = g_SpecWnd;
	if (!h) EnumWindows(SpecFindGameWindow, (LPARAM)&h);
	if (!h) return;
	// Our window procedure, in place from the moment the window exists rather than from the moment a
	// camera settles: it is what keeps the recording playing (and audible) when the launcher stops
	// being the active window, and that can happen while it is still loading.
	SpecClickBlockTick(true);

	const std::string id = g_ReplayMatchId, mode = g_ReplayModeName;
	std::string want = "rVclient - replay";
	if (!id.empty())
	{
		want = "Replay - " + id;
		if (!mode.empty()) want += "  (" + mode + ")";
	}
	else
		want += " (opening)";
	std::wstring wide(want.begin(), want.end());

	wchar_t have[256] = { 0 };
	GetWindowTextW(h, have, 255);
	if (wide != have) SetWindowTextW(h, wide.c_str());
}

static BOOL CALLBACK SpecFindGameWindow(HWND h, LPARAM out)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(h, &pid);
	wchar_t cls[64];
	if (pid == GetCurrentProcessId() && IsWindowVisible(h) && GetClassNameW(h, cls, 64) && wcscmp(cls, L"UnrealWindow") == 0)
	{
		*(HWND*)out = h;
		return FALSE;
	}
	return TRUE;
}
static void SpecClickBlockTick(bool spectating)
{
	if ((spectating || VoiceControls::Enabled()) && !g_SpecWnd)
	{
		HWND h = nullptr;
		EnumWindows(SpecFindGameWindow, (LPARAM)&h);
		if (h)
		{
			g_SpecPrevWndProc = (WNDPROC)SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)SpecWndProc);
			if (g_SpecPrevWndProc) { g_SpecWnd = g_SpecWndShared = h; RVLog::Line("SPECHUD", "spectator: clicks into the game are off while the cursor is hidden"); }
		}
	}
	g_SpecBlockClicks.store(spectating && g_SpecWnd != nullptr, std::memory_order_relaxed);
}
// 1 = borrowed now, 0 = nothing to do, -1 = not a spectator (anymore), -2 = ClientRestart faulted.
static int BorrowWatchedLeaf(APlayerController* pc, AActor* want = nullptr)
{
	__try
	{
		if (!pc || !pc->PlayerState || !pc->PlayerCameraManager) return -1;
		// Live spectate is a server-made spectator (bOnlySpectator). A replay has no server, so its
		// viewer is an ordinary local controller - but the HUD should be the same one, built on the
		// character being watched, so the replay borrows it exactly the same way.
		if (!pc->PlayerState->bOnlySpectator && !ReplayCameraSettled()) return -1;
		if (ReplayActiveLeaf() && ReplayNoHudBorrow()) return 0;   // -RVReplayNoHudBorrow (dev A/B)
		// Live spectate waits to NOTICE the camera move, because the server is the one that made it
		// (ClientSetViewTarget). A replay moves its own camera, so it says outright who to borrow -
		// waiting to notice is what left a replay with the right camera and nobody's HUD.
		AActor* t = want ? want : pc->PlayerCameraManager->ViewTarget.Target;
		if (!t || t == g_SpecBorrowed || !t->IsA(ACharacter::StaticClass())) return 0;
		if (g_SpecBorrowed && IsLiveObjectPtrClient(g_SpecBorrowed)) ((APawn*)g_SpecBorrowed)->Controller = nullptr;   // the last one is not ours anymore
		g_SpecBorrowed = t;
		g_SpecPc = pc;
		pc->ClientRestart((APawn*)t);
		// no input reaches the borrowed character (clicks, moves, mouse look - the camera follows the player)
		((APawn*)t)->DisableInput(pc);
		pc->SetIgnoreMoveInput(true);
		pc->SetIgnoreLookInput(true);
		return 1;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
}
// Everything that goes with taking over the watched player's HUD, in one place so the replay and
// live spectate cannot drift apart: borrow it, then reset the counters that belong to the player we
// just left (their pod levels and pockets arrive with the new HUD's first update).
static int SpecAdoptWatched(APlayerController* pc, AActor* want)
{
	const int b = BorrowWatchedLeaf(pc, want);
	if (b == 1)
	{
		RVLog::Line("SPECHUD", "real HUD on the watched character");
		SpectatorHud::SetRealHud(true);
		g_SpecPods[0] = g_SpecPods[1] = g_SpecPods[2] = -1.f;
		g_SpecInvCacheReset = true;
		g_SpecInvPending = true;
	}
	else if (b == -2) { RVLog::Line("SPECHUD", "real HUD: ClientRestart faulted - overlay HUD stays"); SpectatorHud::SetRealHud(false); }
	return b;
}

static void TickSpectatorCamera()
{
	// Leaving a replay: the world is coming down between demostop and the travel. Borrowing a HUD
	// off an actor in that window is reading something that is already half gone.
	if (g_ReplayLeaving) return;
	static UGameplayStatics* s_Gs = nullptr;
	UWorld* world = UWorld::GWorld[0];
	if (!world) return;
	if (!s_Gs) s_Gs = UObject::FindObject<UGameplayStatics>();
	if (!s_Gs) return;
	APlayerController* pc = s_Gs->GetPlayerController(world, 0);
	const int b = SpecAdoptWatched(pc, nullptr);
	if (b == -1 && g_SpecBorrowed) { g_SpecBorrowed = nullptr; g_SpecPc = nullptr; g_SpecRotHave = false; SpectatorHud::SetRealHud(false); }
	SpecClickBlockTick(b != -1);   // our spectate: no clicks into the game while watching (b == -1: not a spectator)
	// A spectator's voice comes from the player they watch, so the players around that player hear them
	// and they hear those players. It began as a bug; players liked it, so it stays (owner 2026-10-30) -
	// but nobody should find out by surprise. Once per spectate, until "Don't show again".
	{
		static bool s_WasSpectating = false;
		const bool spectating = b != -1 && !ReplayActiveLeaf();
		if (spectating && !s_WasSpectating && VoiceLive::GetVoiceEnabled())
			Notice::ShowHint(L"Voice chat is on while you spectate",
				L"The players near the person you are watching can hear you, and you can hear them. "
				L"To stay quiet, set Microphone mode to Listen Only in the launcher (Settings > Voice).",
				"hint_spectate_voice");
		s_WasSpectating = spectating;
	}
	// Teammates of the watched player in the game's own HUD: right after a switch, then every 3 s.
	if (g_SpecBorrowed && pc) SpecTeamHudTick(pc, b == 1);
	static ULONGLONG s_LastRebuild = 0;
	if (g_SpecHudDirtyAt && g_SpecBorrowed && pc && GetTickCount64() - s_LastRebuild >= 750 && GetTickCount64() - g_SpecHudDirtyAt >= 250)
	{
		g_SpecHudDirtyAt = 0;
		s_LastRebuild = GetTickCount64();
		g_SpecHudRecheckAt = s_LastRebuild + 1500;
		RebuildBorrowedHudLeaf(pc);
		g_SpecPodsPending = true;   // the rebuilt HUD's counters start at 0
		g_SpecInvPending = true;
	}
	else if (g_SpecHudRecheckAt && g_SpecBorrowed && pc && GetTickCount64() >= g_SpecHudRecheckAt)
	{
		g_SpecHudRecheckAt = 0;
		s_LastRebuild = GetTickCount64();
		RebuildBorrowedHudLeaf(pc);
		g_SpecPodsPending = true;
		g_SpecInvPending = true;
	}
	else
	{
		if (g_SpecPodsPending && g_SpecBorrowed && g_SpecPods[0] >= 0.f) { g_SpecPodsPending = false; PushPodsToHud(); }
		if (g_SpecInvPending && g_SpecBorrowed) { g_SpecInvPending = false; RefreshInventoryWidgets(); }
	}
	SmoothSpectatorCameraLeaf(pc);
}

static void ObserveTeammateHud()
{
	static ULONGLONG s_Next = 0;
	static bool s_DumpedScripts = false;
	static UFunction* s_SetVis = nullptr;
	static UClass* s_TIClass = nullptr;
	const ULONGLONG now = GetTickCount64();
	if (now < s_Next) return;
	s_Next = now + 3000;
	if (!LocalPlayerHasReplicatedTeammates()) { s_DumpedScripts = false; return; }
	// Playground only. In Duos/Trios/Squads the game builds the teammate HUD natively;
	// driving it here too meant writing PlayerController/PlayerState pointers into EVERY
	// container in GObjects - including ones from the previous map that are being torn
	// down - which is the best match for the client GC crashes ~1 s after a BR team
	// formed (stale reference with text where the object should be, 2026-09-27/28).
	// In a Playground world always run: the lobby's selection (Solo on every launch since
	// 1.7.45) must not switch the Playground teammate HUD off.
	if (!IsPlaygroundWorld() && (IsBRConfig(MatchConfigNow(nullptr)) || IsBRConfig(s_EomConfig))) return;
	if (!s_SetVis)
		s_SetVis = UObject::FindObject<UFunction>("Function UMG.Widget.SetVisibility");
	if (!s_TIClass)
		for (UObject* o : UObject::FindObjects<UObject>())
			if (o && o->GetName() == "WBP_Sheik_TeammateInfoContainer_C" &&
			    o->IsA(UClass::StaticClass()))
			{ s_TIClass = static_cast<UClass*>(o); break; }
	if (!s_TIClass) return;
	UWorld* world = UWorld::GWorld[0];
	UGameplayStatics* gs = UObject::FindObject<UGameplayStatics>();
	APlayerController* pc = (world && gs) ? gs->GetPlayerController(world, 0) : nullptr;
	APlayerState* ps = pc ? pc->PlayerState : nullptr;
	for (UObject* c : UObject::FindObjects<UObject>())
	{
		if (!IsTeammateContainerLeaf(c, s_TIClass)) continue;
		if (!s_DumpedScripts) DumpContainerScriptsLeaf(c);
		TIHudSnapshot s{};
		DriveTeammateContainerLeaf(c, pc, ps, s_SetVis, &s);
		Say("teammate-hud " + c->GetName() +
			" cVis=" + std::to_string(s.cVis) +
			" TInfo=" + (s.tinfo ? "yes" : "no") +
			" tVis=" + std::to_string(s.tVis) +
			" vboxKids=" + std::to_string(s.vboxKids) +
			" numW=" + std::to_string(s.numW) +
			" gotPawn=" + std::to_string(s.gotPawn));
	}
	if (!s_DumpedScripts) s_DumpedScripts = true;
}

// Last-resort SEH filter for the tick block - map transitions leave stale
// engine pointers (freed GameState/PlayerState/widgets) in every periodic
// scan; an AV must not kill the client. Logged a few times for diagnosis.
static int TickWorkFilter(EXCEPTION_POINTERS* ep)
{
	static int s_Logged = 0;
	if (s_Logged < 10)
	{
		++s_Logged;
		char buf[192];
		snprintf(buf, sizeof(buf),
			"tick-guard: exception 0x%08lX at %p swallowed",
			ep->ExceptionRecord->ExceptionCode,
			ep->ExceptionRecord->ExceptionAddress);
		Say(buf);
	}
	return EXCEPTION_EXECUTE_HANDLER;
}

// POD-only leaf for the retrieval-gate watchdog - the UITitleStorageInterface
// pointer can go stale during map teardown, so the member read and the
// IsDataRetrievalComplete call stay inside __try.
static int RetrievalGateLeaf(USheikGameInstance* gi)
{
	__try
	{
		USheikUITitleStorageInterface* ui = gi ? gi->UITitleStorageInterface : nullptr;
		if (!ui || ui->IsDataRetrievalComplete()) return 0;
		return CompleteEmptyLegalDocRequest(ui);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -99; }
}

// The frontend's data-retrieval gate re-pends its never-completing empty
// legal-document request on EVERY SheikFrontend load (the popup reconstructs
// per map), so IsDataRetrievalComplete flips back to false on the first
// quit-match return and stays there - leaving the mode screen, battle pass
// and title cards permanently empty (the "press R, no modes" bug).
// KickDownloads' one-shot completion only covered the initial load. The
// completion is self-gated: it only fires when the pending list holds ONLY
// the empty legal doc, so real in-flight requests are never disturbed.
// POD-only leaf: exactly what the gate is looking at, and whether retrieval has finished.
// Returns 1 complete, 0 not complete, -1 nothing readable. Read under __try - the interface and
// its pending map are freed under us during map teardown.
static int TitleStorageShapeLeaf(char* out, size_t cap, USheikGameInstance* gi)
{
	__try
	{
		USheikUITitleStorageInterface* ui = gi ? gi->UITitleStorageInterface : nullptr;
		if (!ui) { snprintf(out, cap, "no UITitleStorageInterface yet"); return -1; }
		const auto* b = reinterpret_cast<const uint8_t*>(ui);
		const uint8_t* pending = b + 0x98;
		const auto* entries = *reinterpret_cast<const uint8_t* const*>(pending);
		const int32_t count = *reinterpret_cast<const int32_t*>(pending + 8);
		const int32_t capacity = *reinterpret_cast<const int32_t*>(pending + 12);
		const int32_t freeCount = *reinterpret_cast<const int32_t*>(pending + 0x34);
		const auto* bits = *reinterpret_cast<const uint32_t* const*>(pending + 0x20);
		if (!bits) bits = reinterpret_cast<const uint32_t*>(pending + 0x10);
		int n = snprintf(out, cap, "retrieving=%u complete=%u slots=%d cap=%d free=%d",
			b[0x158], b[0x159], count, capacity, freeCount);
		for (int32_t i = 0; entries && bits && n > 0 && i < count && i < 8 &&
		     static_cast<size_t>(n) + 48 < cap; ++i)
		{
			if (!(bits[i / 32] & (uint32_t(1) << (i % 32)))) continue;
			const uint8_t* entry = entries + i * 0x60;
			n += snprintf(out + n, cap - static_cast<size_t>(n),
				" [%d type=%u files=%d/%d free=%d]", i, entry[0],
				*reinterpret_cast<const int32_t*>(entry + 0x10),
				*reinterpret_cast<const int32_t*>(entry + 0x14),
				*reinterpret_cast<const int32_t*>(entry + 0x3c));
		}
		return b[0x159] ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { snprintf(out, cap, "unreadable (teardown)"); return -1; }
}

static void TickRetrievalGate(ULONGLONG now)
{
	static ULONGLONG next = 0;
	if (now < next) return;
	next = now + 1500;
	USheikGameInstance* gi = FindLiveObject<USheikGameInstance>();
	const int completed = RetrievalGateLeaf(gi);
	if (completed == 1)
		RVLog::Line("LOBBY", "Re-completed native UI retrieval on frontend reload");
	else if (completed < 0 && completed != -99)
	{
		static int lastFailure = 0;
		if (lastFailure != completed)
			RVLog::Line("LOBBY", "Retrieval-gate completion failed: " + std::to_string(completed));
		lastFailure = completed;
	}

	// A FRONTEND THAT IS STUCK NOW SAYS SO.
	//
	// While the game's legal-document lookup keeps missing (g_LegalDocMisses) and
	// retrieval still has not completed, the player is sitting in a frontend with no
	// modes, no title cards and no battle pass - which from their side is an empty,
	// black screen. We used to leave no trace of that at all: the gate declined in
	// silence and the log showed only the game's own repeated error. Say which shape
	// we declined, once a minute, so the next report answers it instead of us
	// guessing from the outside.
	// A MISS AT BOOT IS NOT A STALL.
	//
	// The first run of this showed what a healthy start looks like: seven pending requests, one
	// per title-storage category, the legal document among them - and one legal-document miss
	// while they are all still in flight. Retrieval completes a few seconds later. Reporting
	// that as "title data stalled" would put a frightening line in every player's log on every
	// boot, which is how a diagnostic stops being read at all.
	//
	// A real stall is the one in the report that started this: the miss repeating for as long as
	// the game is open with retrieval never completing. So the clock starts at the first miss and
	// nothing is said until it has been wrong for half a minute, and it is reset the moment
	// retrieval does complete, so a later stall is timed from its own beginning.
	const unsigned long misses = g_LegalDocMisses.load(std::memory_order_relaxed);
	char shape[320] = {};
	const int retrieved = TitleStorageShapeLeaf(shape, sizeof shape, gi);   // 1 done, 0 not, -1 unreadable

	// Whether retrieval has finished is a FLAG on the interface, and that is what decides this.
	// It used to be inferred from what the gate returned, and the gate returns 0 both for "I did
	// nothing because something else is in flight" and for "I did nothing because it is already
	// complete" - so the line fired on a frontend that was perfectly fine, printing "stalled"
	// next to its own complete=1. Read the flag; never guess it from somebody else's return.
	static ULONGLONG firstMiss = 0;
	if (retrieved != 0) firstMiss = 0;                          // finished, or nothing to read: clean slate
	else if (misses > 0 && !firstMiss) firstMiss = now;
	if (retrieved == 0 && misses > 0 && firstMiss && now - firstMiss >= 30000)
	{
		static ULONGLONG nextStall = 0;
		if (now >= nextStall)
		{
			nextStall = now + 60000;
			RVLog::Line("LOBBY", "Title data stalled for " + std::to_string((now - firstMiss) / 1000) +
				"s: " + std::to_string(misses) + " legal-document misses, gate said " +
				std::to_string(completed) + " - " + shape);
		}
	}
}

// Billboard ("No Billboard Data Available!") on first load. The notices
// carousel calls USheikNoticesManager::GetProcessedNotices once at Construct;
// at boot the UI title-storage data isn't retrieved yet (UITitleStorage+0x159
// == 0), so the manager returns an empty list and the carousel never asks
// again. The manager caches only a successful pass (+0x40 = processed,
// +0x38 = count). Once the data is in, re-run the carousel's Construct graph;
// retry only while the manager still reports zero notices so a success never
// runs twice (no duplicate carousel entries). A quit-match frontend reload
// builds fresh widgets with data ready, so this is first-load only.
static int NoticesReadyLeaf(USheikGameInstance* gi)
{
	__try
	{
		if (!gi || !gi->UITitleStorageInterface || !gi->NoticesManager) return 0;
		if (!reinterpret_cast<uint8_t*>(gi->UITitleStorageInterface)[0x159]) return -1;
		const auto* nm = reinterpret_cast<const uint8_t*>(gi->NoticesManager);
		if (nm[0x40] && *reinterpret_cast<const int32_t*>(nm + 0x38) > 0) return 2;
		return 1;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -99; }
}

// GetProcessedNotices also requires the frontend store's wallet ready flag
// (FrontendHUD+0x520 store -> +0x230 SheikWalletSystem -> +0x88). Retail sets
// it in the store's OnQueryEntitlementsComplete (exe+0x142FE60) after the
// boot SyncOfflinePurchases; in native mode that query runs pre-auth, fails,
// and nothing re-issues it until the quit-match loading screen's entitlement
// refresh. KickDownloads' BuildMapping has already built the wallet asset
// map by now, so mark every live wallet ready - owned-item unlocks still
// arrive through the loading-screen refresh as before.
static int MarkWalletsReadyLeaf(UObject* wallet)
{
	__try
	{
		uint8_t* flag = reinterpret_cast<uint8_t*>(wallet) + 0x88;
		if (*flag) return 0;
		*flag = 1;
		return 1;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -99; }
}

static void MarkWalletsReady()
{
	int marked = 0;
	for (USheikWalletSystem* w : UObject::FindObjects<USheikWalletSystem>())
		if (w && w->GetName().find("Default__") == std::string::npos &&
			MarkWalletsReadyLeaf(w) == 1)
			++marked;
	if (marked)
		RVLog::Line("PROFILE", "Marked " + std::to_string(marked) +
			" wallet system(s) ready after BuildMapping");
}

// Title Card preview character. ASheikTitleCardFrontendUtility dresses its
// preview at frontend load - on first boot that's before the character
// profile downloads, so the card shows the bare default body instead of the
// player's Rumbler (the quit-match reload rebuilds it with data present).
// Once KickDownloads is past the player-data stages, re-run the utility's
// own setup: spawn the preview if it doesn't exist, then SetupTitleCardLoadout
// re-applies the profile + title-card loadout. One pass per utility instance.
static void TickTitleCardPreview(const ULONGLONG now)
{
	static ULONGLONG next = 0;
	static const void* s_Done = nullptr;
	if (now < next || g_KickState != 99) return; // all kick downloads done
	next = now + 3000;
	static UClass* s_Cls = nullptr;
	if (!s_Cls) s_Cls = UObject::FindObject<UClass>("Class Sheik.SheikTitleCardFrontendUtility");
	if (!s_Cls) return;
	for (UObject* o : UObject::FindObjects<UObject>())
	{
		if (!o || !o->IsA(s_Cls) || o == s_Done ||
			o->GetName().find("Default__") != std::string::npos)
			continue;
		auto* util = static_cast<ASheikTitleCardFrontendUtility*>(o);
		const bool hadPreview = util->Customizer != nullptr;
		if (!hadPreview)
			if (UFunction* fn = FindClassFunction(o, "SpawnCharacterPreview"))
				GuardedProcessEvent(o, fn, nullptr);
		if (UFunction* fn = FindClassFunction(o, "SetupTitleCardLoadout"))
			GuardedProcessEvent(o, fn, nullptr);
		s_Done = o;
		RVLog::Line("LOBBY", std::string("Title card preview re-setup (preview ") +
			(hadPreview ? "existed" : "spawned") + ", customizer " +
			(util->Customizer ? "set" : "null") + ")");
		return;
	}
}

static void TickNoticesCarousel(const ULONGLONG now)
{
	static ULONGLONG next = 0;
	static int attempts = 0;
	// 20 x 3s: the notices title-storage list can land a few seconds after the
	// UI data flag, and on a slow backend or connection well after that.
	if (attempts >= 20 || now < next) return;
	next = now + 3000;
	// Kick flow is 0,1,8,2,3,4,5,7,9,99 - wallet BuildMapping ran once we're
	// at 7/9/99 (8 is the early player-data wait, NOT past state 5).
	if (g_KickState != 7 && g_KickState != 9 && g_KickState != 99) return;
	MarkWalletsReady();
	USheikGameInstance* gi = FindLiveObject<USheikGameInstance>();
	const int ready = NoticesReadyLeaf(gi);
	static int lastReady = 99;
	if (ready != lastReady)
	{
		lastReady = ready;
		RVLog::Line("LOBBY", "Notices gate=" + std::to_string(ready) +
			" (2 has notices, 1 ready, 0 no manager, -1 UI data flag unset)");
	}
	if (ready == 2) { attempts = 20; return; } // manager already has notices
	if (ready != 1) return;
	// Find the carousel's widget class by its short name. The full-path lookup
	// used before never matched, so this retry silently never ran and the
	// billboard only filled when the data happened to beat the widget's
	// Construct ("No Billboard Data Available!" whenever it didn't).
	static UClass* s_Cls = nullptr;
	if (!s_Cls)
		for (UObject* o : UObject::FindObjects<UObject>())
			if (o && o->GetName() == "WBP_Sheik_NoticesCarousel_C" && o->IsA(UClass::StaticClass()))
			{ s_Cls = static_cast<UClass*>(o); break; }
	if (!s_Cls)
	{
		static bool s_Warned = false;
		if (!s_Warned) { s_Warned = true; RVLog::Line("LOBBY", "Notices carousel class not loaded yet - retrying"); }
		return;
	}
	++attempts;
	// Replay the carousel's own "data is ready" events, the way the title card
	// fix calls its utility's setup (TickTitleCardPreview). Re-running Construct
	// alone was tried and left the manager empty: the carousel only builds once
	// BOTH its entitlements-owned and title-storage events have fired, and on
	// first boot the entitlements one never does - the wallet is marked ready
	// by hand (MarkWalletsReady), which broadcasts nothing.
	// Parameters are only ever none, or one bool (passed as true); any other
	// signature is skipped and logged rather than called with guessed bytes.
	static const char* const kSteps[] = {
		"OnEntitlementsOwnedRefreshed", "OnTitleStorageDataRetrieved", "TryIntitialize" };
	static bool s_Dumped = false;
	int carousels = 0, calls = 0;
	for (UObject* o : UObject::FindObjects<UObject>())
	{
		if (!o || !o->IsA(s_Cls) || o->GetName().find("Default__") != std::string::npos)
			continue;
		++carousels;
		for (const char* step : kSteps)
		{
			UFunction* fn = FindClassFunction(o, step);
			if (!fn) continue;
			if (!s_Dumped)
				Say(std::string("notices-carousel ") + step + " parms=" + std::to_string(fn->NumParms) +
					" size=" + std::to_string(fn->ParmsSize));
			if (fn->ParmsSize > 1) continue;
			uint8_t parms[8] = { 1 };   // lone bool param -> true; ignored when there are none
			if (GuardedProcessEvent(o, fn, fn->ParmsSize ? parms : nullptr)) ++calls;
		}
		s_Dumped = true;
	}
	RVLog::Line("LOBBY", "Notices carousel data events replayed: " + std::to_string(calls) +
		" call(s) on " + std::to_string(carousels) + " carousel(s) -> manager " +
		(NoticesReadyLeaf(gi) == 2 ? "has notices" : "still empty"));
}

// POD-only leaf for the battle-pass tier watchdog - the progression-system
// and manager pointers can go stale during map teardown, so all reads and
// the native call stay inside __try.
// Returns 1 when the tier table loaded, 0 when there is nothing to do yet,
// <0 on signature/fault errors.
static int BattlePassTiersLeaf(USheikGameInstance* gi)
{
	__try
	{
		if (!gi) return 0;
		auto* prog = reinterpret_cast<uint8_t*>(gi->ProgressionSystem); // +0x0C50
		if (!prog) return 0;
		// +0x210 = UBattlePassProgressionManager. ParseProgressionData only
		// loads tiers when the manager exists — on first boot the parse runs
		// before the manager is created, so CurrentBattlePassTiers stays
		// empty and the battle-pass screen spins forever. A quit-match
		// frontend reload re-parses with the manager alive, which is why it
		// works there.
		auto* mgr = *reinterpret_cast<uint8_t**>(prog + 0x210);
		if (!mgr) return 0;
		// +0x70 = CurrentBattlePassTiers count (the native function also
		// early-outs on this, but skip the call entirely once populated).
		if (*reinterpret_cast<const int32_t*>(mgr + 0x70) > 0) return 0;
		auto* exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
		// UBattlePassProgressionManager::SetBattlePassTiersForSeason
		// (exe+0x13E9A70) — this-only call; internally validates the seasons
		// data and returns 0 when no season entry exists, so it is safe to
		// retry until it lands.
		static const uint8_t sig[] = { 0x48,0x89,0x5C,0x24,0x18,0x48,0x89,0x74,0x24,0x20,
									   0x55,0x57,0x41,0x55,0x41,0x56,0x41,0x57 };
		if (memcmp(exe + 0x13e9a70, sig, sizeof(sig))) return -1;
		return reinterpret_cast<char(__fastcall*)(void*)>(exe + 0x13e9a70)(mgr) ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -99; }
}

static void TickBattlePassTiers(const ULONGLONG now)
{
	static ULONGLONG next = 0;
	if (now < next) return;
	next = now + 5000;
	const int r = BattlePassTiersLeaf(FindLiveObject<USheikGameInstance>());
	if (r == 1)
		RVLog::Line("LOBBY", "Loaded battle-pass tiers after first-load manager gap");
	else if (r < 0 && r != -99)
	{
		static int lastFailure = 0;
		if (lastFailure != r)
			RVLog::Line("LOBBY", "Battle-pass tier watchdog failed: " + std::to_string(r));
		lastFailure = r;
	}
}

// ---- playing a STREAMED recording ----------------------------------------------------------
// A streamed match replay (backend replay-stream.js) is played straight from the backend by Unreal's HTTP replay
// streamer. "demoplay" cannot ask for it: this build's console command ignores anything after the name and always
// uses the default (local-file) streamer - tested 2026-10-30, "PlayReplay: Attempting to play demo ... Failed.
// DemoNotFound". So the engine's own UReplaySubsystem::PlayReplay is called with the option instead:
//   bool PlayReplay(UReplaySubsystem* this, const FString& Name, UWorld* WorldOverride, const TArray<FString>& Options)
// at exe+0x33C0580 (found by its "PlayReplay: Attempting to play demo %s" log line; it sits next to the
// StartRecordingReplay Server.dll calls, exe+0x33C31E0 - same build on clients and servers). WorldOverride null =
// the subsystem's own world. The address is where the launcher's Engine.ini says ([HttpNetworkReplayStreaming]).
// A demo name carrying " ReplayStreamerOverride=..." is a streamed one; anything else is a file, played as before.
static constexpr uintptr_t kPlayReplayRva = 0x33C0580;
using FnPlayReplay = bool(__fastcall*)(void* self, const FString* name, void* worldOverride, const TArray<FString>* options);

static int PlayReplayLeaf(void* subsystem, const wchar_t* name, const wchar_t* option)
{
	__try
	{
		FString demo(name), opt(option);
		TArray<FString> options;
		options._data = &opt; options._count = 1; options._max = 1;
		auto play = (FnPlayReplay)(reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + kPlayReplayRva);
		return play(subsystem, &demo, nullptr, &options) ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static void PlayDemoByName(const std::string& name)
{
	const size_t sp = name.find(' ');
	if (sp == std::string::npos)
	{
		PatchExecuteConsoleCmd((L"demoplay " + std::wstring(name.begin(), name.end())).c_str());
		return;
	}
	const std::string session = name.substr(0, sp), option = name.substr(sp + 1);
	UReplaySubsystem* rs = FindLiveObject<UReplaySubsystem>();
	if (!rs)
	{
		RVLog::Line("REPLAY", "no replay subsystem in this game - cannot play the stream");
		return;
	}
	const std::wstring ws(session.begin(), session.end()), wo(option.begin(), option.end());
	const int r = PlayReplayLeaf(rs, ws.c_str(), wo.c_str());
	RVLog::Line("REPLAY", (std::string("playing stream ") + session + (r == 1 ? " - started" : r == 0 ? " - the engine refused it" : " - the call faulted")).c_str());
}

// ---------------------------------------------------------------------------
// Voice/chat support (ported from the full client's Hook.cpp)
// ---------------------------------------------------------------------------

// ExecuteConsoleCommand("open <ip:port>") etc. on the game thread - used to
// action Discord/launcher join requests parked via DiscordPresence::QueueJoin.
static bool PatchExecuteConsoleCmd(const wchar_t* Cmd)
{
	static UFunction* s_ExecConsoleCmdFn = nullptr;
	if (!s_ExecConsoleCmdFn)
		s_ExecConsoleCmdFn = UObject::FindObject<UFunction>(
			"Function Engine.KismetSystemLibrary.ExecuteConsoleCommand");

	UKismetSystemLibrary* KSL = UObject::FindObject<UKismetSystemLibrary>();
	UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
	if (s_ExecConsoleCmdFn && KSL && World)
	{
		struct {
			UObject* WorldContextObject;
			FString Command;
			APlayerController* SpecificPlayer;
		} Params;
		Params.WorldContextObject = World;
		Params.Command = FString(Cmd);
		Params.SpecificPlayer = nullptr;
		GuardedProcessEvent(KSL, s_ExecConsoleCmdFn, &Params);
		return true;
	}
	return false;
}

// Dedicated server this client plays on: -RVGameServer=ip:port (launcher) or
// RVGameServer.txt next to the exe. Scopes the ODIN voice room per server.
static const std::string& ConfiguredGameServer()
{
	static const std::string server = [] {
		std::wstring w = ReadCommandLineOption(L"-RVGameServer");
		std::string s(w.begin(), w.end());
		if (s.empty())
		{
			char path[MAX_PATH] = {};
			if (GetModuleFileNameA(nullptr, path, MAX_PATH))
			{
				std::string p(path);
				p = p.substr(0, p.find_last_of("\\/") + 1) + "RVGameServer.txt";
				FILE* f = nullptr;
				if (fopen_s(&f, p.c_str(), "rb") == 0 && f)
				{
					char buf[128] = {};
					fread(buf, 1, sizeof(buf) - 1, f);
					fclose(f);
					s = buf;
				}
			}
		}
		const size_t a = s.find_first_not_of(" \t\r\n");
		const size_t b = s.find_last_not_of(" \t\r\n");
		return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
	}();
	return server;
}

// POD-only SEH leaf: local pawn position + facing via the direct pointer chain
// GWorld -> OwningGameInstance -> LocalPlayers[0] -> PlayerController -> Pawn.
// No UObject-array walk; the actor calls are cheap ProcessEvents.
static bool SampleLocalPawnLeaf(UWorld* world, float pos[3], float fwd[3], float right[3], bool* out)
{
	*out = false;
	__try
	{
		if (!world || !world->OwningGameInstance) return false;
		auto& players = world->OwningGameInstance->LocalPlayers;
		if (players.Count() < 1 || !players[0]) return false;
		APlayerController* pc = players[0]->PlayerController;
		if (!pc || !pc->Pawn) return false;
		const FVector p = pc->Pawn->K2_GetActorLocation();
		const FVector f = pc->Pawn->GetActorForwardVector();
		const FVector r = pc->Pawn->GetActorRightVector();
		pos[0] = p.X; pos[1] = p.Y; pos[2] = p.Z;
		fwd[0] = f.X; fwd[1] = f.Y; fwd[2] = f.Z;
		right[0] = r.X; right[1] = r.Y; right[2] = r.Z;
		// Out of the match: the camera is on something other than a living character of ours
		// (a spectator pawn after a KO, or our own body lying KO'd). See VoiceLive::PublishLocalPawn.
		APawn* pw = pc->Pawn;
		*out = !pw->IsA(ASheikCharacter::StaticClass()) || static_cast<AIGCharacter*>(pw)->bIsDead;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// POD-only SEH leaf: mode/team from the world's own GameState pointer.
static bool ReadGameModeLeaf(UWorld* world, UClass* gsClass, int* mode, int* team)
{
	__try
	{
		if (!world || !gsClass) return false;
		AGameStateBase* gs = world->GameState;
		if (!gs || !gs->IsA(gsClass)) return false;
		auto* sgs = static_cast<ASheikGameStateCommon*>(gs);
		*mode = (int)sgs->CurrentGameModeType;
		*team = (int)sgs->CurrentTeamMode;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Lobby nameplate fix. In the frontend (a local world) the local PlayerState's name is the
// engine's default nickname - the PC name ("DESKTOP-PC") - not the player's account,
// so the lobby showed the PC name above your own character. Keep it on the account name
// (-RVGuestName, which the launcher sets to the launcher username). In a match the server
// sets it from the login (NAMEFIX), so this only runs in the frontend.
// 1 = rewritten, 0 = already right, -1 = unreadable.
static int FixLocalLobbyNameLeaf(void* ps, const wchar_t* want, int32_t wantLenWithNul)
{
	__try
	{
		struct FStringLayout { wchar_t* Data; int32_t Count; int32_t Max; };
		auto* f = reinterpret_cast<FStringLayout*>(reinterpret_cast<uint8_t*>(ps) + 0x300);   // PlayerNamePrivate
		if (f->Data && f->Count == wantLenWithNul && wcsncmp(f->Data, want, wantLenWithNul) == 0)
			return 0;
		return SetEngineFString(f, want, wantLenWithNul) ? 1 : -1;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static void FixLocalLobbyName(UWorld* world)
{
	const std::wstring& name = ResolvedGuestName();
	if (!world || name.empty()) return;
	UGameplayStatics* gs = UObject::FindObject<UGameplayStatics>();
	APlayerController* pc = gs ? gs->GetPlayerController(world, 0) : nullptr;
	APlayerState* ps = pc ? pc->PlayerState : nullptr;
	if (!ps) return;
	const int r = FixLocalLobbyNameLeaf(ps, name.c_str(), (int32_t)name.size() + 1);
	if (r == 1)
	{
		static UFunction* s_OnRepName = UObject::FindObject<UFunction>("Function Engine.PlayerState.OnRep_PlayerName");
		if (s_OnRepName) GuardedProcessEvent(ps, s_OnRepName, nullptr);   // refresh nameplates / UI
		static int s_Logged = 0;
		if (s_Logged++ < 5)
			Say("LOBBYNAME local player name set to the account name '" + std::string(name.begin(), name.end()) + "' (was the PC name)");
	}
}

// POD-only SEH leaf: the world's replicated game flow state (-1 = unknown).
static int ReadGameFlowLeaf(UWorld* world, UClass* gsClass)
{
	__try
	{
		if (!world || !gsClass) return -1;
		AGameStateBase* gs = world->GameState;
		if (!gs || !gs->IsA(gsClass)) return -1;
		return (int)static_cast<ASheikGameStateCommon*>(gs)->CurrentGameFlow.State;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// Tell the match server our own name over our own connection. The DS can only match
// login options (?Name=) to connections by arrival order (every client shares the same
// empty net id), so players joining together could get each other's nameplates -
// "Now Spectating <name>" on someone else (report 2026-09-27). ServerChangeName is a
// server RPC on OUR PlayerController, so it lands on exactly our PlayerState; the DS
// (Beta Version/dllmain.cpp, g_ConfirmedNames) prefers it over the order-based guess.
// Sent ~3 s after a match map loads and again at ~15 s in case the first was lost.
static ULONGLONG s_NameSendAt[2] = { 0, 0 };
static void SendNameToServerLeaf(APlayerController* pc, const wchar_t* name)
{
	__try { pc->ServerChangeName(FString(name)); }
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}
// Host tools (self-host): the Self-Host launcher gives a community host's game its host key in RVCLIENT_HOST_KEY (and
// starts it with -RVDevConsole). It goes to the match server over OUR connection, right after our name, as
// ServerExec("RVHOSTKEY <key>"): the server takes it before anything runs, asks the backend, and then allows this
// player's admin / debug commands. Not set = not a host = nothing is sent.
static void SendHostKeyLeaf(APlayerController* pc, const wchar_t* msg)
{
	__try { pc->ServerExec(FString(msg)); }
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}
// The current host key ("" = not a host). It starts as RVCLIENT_HOST_KEY and then follows the admin page live: the
// launcher sends HOSTTOOLS|<key or -> over the bridge whenever console access changes (RVSetHostKey), so taking it
// away closes the console within seconds - no restart. Any thread reads it; the bridge thread writes it.
static SRWLOCK g_HostKeyLock = SRWLOCK_INIT;
static std::wstring g_HostKey;
static std::atomic<int> g_HostKeyVer{ 0 };   // bumped on every change from the launcher
static bool ValidHostKey(const std::wstring& k)
{
	if (k.size() < 20 || k.size() > 100) return false;
	for (wchar_t c : k)
		if (!((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'-' || c == L'_')) return false;
	return true;
}
static std::wstring HostKeyNow()
{
	static const bool s_FromEnv = [] {
		wchar_t key[128] = {};
		const DWORD n = GetEnvironmentVariableW(L"RVCLIENT_HOST_KEY", key, 128);
		AcquireSRWLockExclusive(&g_HostKeyLock);
		if (n > 0 && n < 128 && g_HostKeyVer.load() == 0 && ValidHostKey(key)) g_HostKey = key;
		ReleaseSRWLockExclusive(&g_HostKeyLock);
		return true;
	}();
	(void)s_FromEnv;
	AcquireSRWLockShared(&g_HostKeyLock);
	std::wstring k = g_HostKey;
	ReleaseSRWLockShared(&g_HostKeyLock);
	return k;
}
// Bridge thread (PatchBridge.cpp, HOSTTOOLS): console access given ("<key>") or taken away ("").
void RVSetHostKey(const std::string& key)
{
	HostKeyNow();   // the start-up key first, so it can never overwrite this one
	std::wstring w(key.begin(), key.end());
	if (!ValidHostKey(w)) w.clear();
	AcquireSRWLockExclusive(&g_HostKeyLock);
	const bool changed = g_HostKey != w;
	g_HostKey = w;
	ReleaseSRWLockExclusive(&g_HostKeyLock);
	g_HostKeyVer++;
	if (changed) Say(w.empty() ? "HOSTTOOLS console access taken away - the console closes" : "HOSTTOOLS console access given - the console opens");
}
// This player is one of the community's hosts right now.
static bool SelfHostHasHostKey() { return !HostKeyNow().empty(); }
static void MaybeSendHostKey(APlayerController* pc)
{
	const std::wstring k = HostKeyNow();
	if (k.empty()) return;
	static std::wstring s_Msg;   // FString aliases it during the call (game thread only)
	s_Msg = L"RVHOSTKEY " + k;
	SendHostKeyLeaf(pc, s_Msg.c_str());
	Say("HOSTTOOLS sent our host key to the match server");
}
static void MaybeSendNameToServer(ULONGLONG now)
{
	for (auto& at : s_NameSendAt)
	{
		if (!at || now < at) continue;
		at = 0;
		APlayerController* pc = FindLiveObject<APlayerController>();
		if (!pc) continue;
		static std::wstring s_Name;   // FString aliases it during the call
		s_Name = ResolvedGuestName();
		if (s_Name.empty()) continue;
		SendNameToServerLeaf(pc, s_Name.c_str());
		Say("NAMEFIX sent our name to the match server");
		MaybeSendHostKey(pc);
	}
}

// GAME THREAD - feeds the voice threads and Discord Rich Presence without
// walking the UObject array. The previous version ran three FindObjects<> walks
// plus GetFullName() every 100ms (and the loading hook ticks through map loads),
// which is what made load-in lag. Now:
//  - world name / menu / collectible-world state recomputed only when GWorld
//    changes (frontend map == "at a menu", so voice leaves its room there);
//  - pawn position/facing sampled every 100ms via the direct pointer chain;
//  - game mode for Discord read from World->GameState once a second.
// The game server this client is really connected to (2026-10-12). Matchmaking sends players to many servers
// (every region and host), but the voice room, the launcher's "You're here" and Discord's
// server name / Join link all used -RVGameServer - the launcher's default address, the same for everyone -
// so every match on every server shared ONE voice room. Matchmaking travel doesn't go through "open ip:port"
// either. The engine keeps the address it travelled to in the world's URL (UWorld::URL, an FURL: Protocol
// "unreal", Host, Port - native, not in our SDK dump): find it by its shape. POD-only SEH leaf (C2712).
struct RawFStr { const wchar_t* Data; int32_t Count; int32_t Max; };
static bool ReadWorldServerUrlLeaf(UWorld* w, wchar_t* host, int cap, int* port)
{
	if (!w) return false;
	const uint8_t* base = reinterpret_cast<const uint8_t*>(w);
	for (size_t off = 0x28; off + 0x28 <= 0x7A0; off += 8)
	{
		__try
		{
			const RawFStr* proto = reinterpret_cast<const RawFStr*>(base + off);
			if (proto->Count != 7 || !proto->Data || wcscmp(proto->Data, L"unreal") != 0) continue;
			const RawFStr* h = reinterpret_cast<const RawFStr*>(base + off + 0x10);
			const int32_t p = *reinterpret_cast<const int32_t*>(base + off + 0x20);
			if (!h->Data || h->Count < 4 || h->Count > cap || p <= 0 || p > 65535) continue;
			bool ok = h->Data[h->Count - 1] == 0;
			for (int i = 0; ok && i < h->Count - 1; i++)
			{
				const wchar_t c = h->Data[i];
				// ':' '[' ']' = an IPv6 host (2026-11-23: a joined-over-IPv6 match fell back to the shared voice room).
				ok = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c == L'.' || c == L'-' ||
					c == L':' || c == L'[' || c == L']';
			}
			if (!ok) continue;
			{
				// Without the brackets: the voice key / server list use the plain address.
				const wchar_t* from = h->Data; int n = h->Count;
				if (n > 3 && from[0] == L'[' && from[n - 2] == L']') { from++; n -= 2; }
				wmemcpy(host, from, n - 1); host[n - 1] = 0;
			}
			*port = p;
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { continue; }
	}
	return false;
}

// At the menu (Frontend / entry world), for the launcher link: the player is on no server there, so the
// SRV| line says "" (owner 2026-11-22: the launcher kept a private server's Join greyed out after its match,
// because the last server's address was still reported). The voice room key is NOT cleared - an empty key
// moves voice to the worldwide fallback room.
static std::atomic<bool> g_RvAtMenu{ true };
bool RVIsAtMenu() { return g_RvAtMenu.load(); }

static void PublishVoiceAndPresenceState(ULONGLONG now)
{
	MaybeSendNameToServer(now);
	static ULONGLONG s_NextPawn = 0, s_NextMode = 0, s_NextUrlTry = 0;
	static UWorld* s_LastWorld = nullptr;
	static int s_UrlTries = 0;   // world URL reads left for this world (server address, see above)
	static bool s_AtMenu = true, s_Collectible = false;
	UWorld* world = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
	if (world != s_LastWorld)
	{
		s_LastWorld = world;
		const std::string name = world ? world->GetName() : std::string();
		s_AtMenu = !world || name.find("Frontend") != std::string::npos ||
			name.find("SheikEntry") != std::string::npos;
		s_Collectible = name.find("CollectibleWorld") != std::string::npos;
		VoiceLive::PublishFrontendState(s_AtMenu, s_Collectible);
		// Scope the voice room (and "You're here" / Discord) to the server this world is really on: its
		// URL is read below for a few seconds; only if it never shows does -RVGameServer stand in.
		s_UrlTries = s_AtMenu ? 0 : 20;
		s_NextUrlTry = now;
		Say("world -> '" + name + "' atMenu=" + (s_AtMenu ? "1" : "0"));
#if RVCLIENT_WITH_CONTRIB_MODULES
		if (world) Ipv6SetupOnce();
		if (world && !s_AtMenu && s_V6JoinAt) { s_V6JoinAt = 0; Say("IPV6 reached the match over IPv6"); }
		if (world && !s_AtMenu && s_V4JoinWithV6At) { s_V4JoinWithV6At = 0; Say("IPV6 reached the match over IPv4 with game IPv6 on"); }
#endif
		if (!s_AtMenu && world) { s_NameSendAt[0] = now + 3000; s_NameSendAt[1] = now + 15000; }
		else { s_NameSendAt[0] = s_NameSendAt[1] = 0; }
		// New world (Play Again travels straight from the EOM into the next match - no
		// frontend and no GameState BeginPlay on that path): start the match state clean.
		s_EomShownThisMatch = false;
		s_EomConfig.clear();
		s_EomRoundOver = false;
		s_PlayAgainSearching = false;
		s_WorldSawMatchFlow = false;
		// Back in the lobby: forget the last match's config. (Not on a match world - the
		// join event that sets it fires just BEFORE the travel into that world.)
		if (s_AtMenu) s_JoinedConfig.clear();
		g_RvAtMenu.store(s_AtMenu);
		if (TestKeeperEnabled()) DeleteFileW(WinnerMarkerPath().c_str());
	}
	if (s_UrlTries > 0 && now >= s_NextUrlTry)
	{
		s_NextUrlTry = now + 250;
		wchar_t host[72] = {};
		int port = 0;
		if (ReadWorldServerUrlLeaf(world, host, 64, &port))
		{
			s_UrlTries = 0;
			std::string h;
			for (const wchar_t* c = host; *c; ++c) h += (char)*c;
			// 127.0.0.1 = a local test stack, or a direct join to this PC: the room is still per server (port).
			// Joined over IPv6: the room (and "You're here") use the server's main IPv4 address from the server
			// list, so players who joined the same server over IPv4 and over IPv6 share one voice room.
			std::string key = h + ":" + std::to_string(port);
#if RVCLIENT_WITH_CONTRIB_MODULES
			if (h.find(':') != std::string::npos)
			{
				const std::string primary = CommunityTab::PrimaryEndpointFor(h, port);
				key = !primary.empty() ? primary : "[" + h + "]:" + std::to_string(port);
			}
#endif
			Say("world URL: connected to " + h + ":" + std::to_string(port) + " - voice room bound to this server" +
				(key != h + ":" + std::to_string(port) ? " (as " + key + ")" : std::string()));
			VoiceBridge::SetGameServer(key);
		}
		else if (--s_UrlTries == 0 && !ConfiguredGameServer().empty())
		{
			Say("world URL: no server address found (offline world?) - falling back to -RVGameServer");
			VoiceBridge::SetGameServer(ConfiguredGameServer());
		}
	}
	if (now >= s_NextPawn)
	{
		s_NextPawn = now + 100;
		float pos[3], fwd[3], right[3];
		bool out = false;
		const bool valid = !s_AtMenu && SampleLocalPawnLeaf(world, pos, fwd, right, &out);
		VoiceLive::PublishLocalPawn(valid, pos, fwd, right, out);
	}
	if (now >= s_NextMode)
	{
		s_NextMode = now + 1000;
		static UClass* s_GsClass = ASheikGameStateCommon::StaticClass();
		int mode = 0, team = 0;
		const bool have = !s_AtMenu && ReadGameModeLeaf(world, s_GsClass, &mode, &team) && mode != 0;
		DiscordPresence::PublishGameState(mode, team, have);
		if (s_AtMenu && world && !s_Collectible) FixLocalLobbyName(world);
		if (!s_AtMenu && !s_WorldSawMatchFlow)
		{
			const int flow = ReadGameFlowLeaf(world, s_GsClass);
			if (flow >= 1 && flow <= 4)
			{
				s_WorldSawMatchFlow = true;
				Say("MATCHFLOW this world ran a BR match phase (flow=" + std::to_string(flow) + ")");
			}
		}

		// Queued Discord join - console command touches UObjects, game thread
		// only. (Moves to a native party join with the identity work.)
		const std::string joinAddr = DiscordPresence::TakePendingJoin();
		if (!joinAddr.empty())
		{
			const std::wstring cmd = L"open " + std::wstring(joinAddr.begin(), joinAddr.end());
			Say("join accepted - connecting to " + joinAddr);
			PatchExecuteConsoleCmd(cmd.c_str());
		}
	}
}

// Developer console - moved here from cnsl.dll (the old TrashUUU console unlocker, 2026-10-09).
// cnsl.dll built the console on a fixed 8 s timer after injection; on slow PCs and under
// Winlator/Box64 the engine was not ready by then and the game crashed on the game thread
// (players saw a black screen). Here it runs on the game thread and only once the engine has
// its viewport, then just re-checks now and then in case the viewport was rebuilt.
// Key: the engine's own console key (~). cnsl.dll used Comma; ~ is the Unreal standard and
// can't clash with typing a comma.
// DEVELOPERS ONLY (2026-10-12): players used the console for FOV glitches (fov 120) and other
// commands. The console is built only when the game starts with -RVDevConsole (never passed for
// players); without it there is no console, and one added by some other mod (an old console
// unlocker) is taken away again - the shipping game itself has none.

// Console access given while already in a match: the new key goes to that match's server now (on a later join it goes
// with our name, MaybeSendNameToServer). Game thread.
static void TickHostKey()
{
	static int s_Seen = 0;
	const int v = g_HostKeyVer.load();
	if (v == s_Seen) return;
	s_Seen = v;
	if (!InMatchWorld()) return;
	if (APlayerController* pc = FindLiveObject<APlayerController>()) MaybeSendHostKey(pc);
}
static void EnsureDevConsole(ULONGLONG now)
{
	static bool s_Done = false;
	static ULONGLONG s_Next = 0;
	// Self-host: the console is for the community's hosts - their Self-Host launcher passes the host key the backend
	// gave them (the server still checks that key before it runs any admin / debug command). A release build ignores
	// -RVDevConsole (TestArg), so the key is what turns it on here. Checked every 2 s: console access given or taken
	// away on the admin page reaches the game through the launcher (RVSetHostKey) and applies at once.
	if (now < s_Next) return;
	s_Next = now + 2000;
	const bool s_Allowed = SelfHostHasHostKey();

	UGameEngine* engine = FindLiveObject<UGameEngine>();
	if (!engine || !engine->GameViewport) return;
	UGameViewportClient* vp = engine->GameViewport;
	if (!s_Allowed)
	{
		if (vp->ViewportConsole)
		{
			vp->ViewportConsole = nullptr;   // the shipping state: no console, ~ does nothing
			Say("console removed (players have none; -RVDevConsole keeps it for developers)");
		}
		s_Next = now + 3000;
		return;
	}
	if (vp->ViewportConsole) { s_Done = true; return; }
	// The shipping game leaves the engine's console class empty (it is filled only in builds with a console), so
	// nothing was ever created and ~ did nothing (self-host host test 2026-12-17). The engine's own Console class is
	// still in the game: use it.
	if (!engine->ConsoleClass)
	{
		static bool s_Said = false;
		UClass* cls = UConsole::StaticClass();
		if (!cls) { if (!s_Said) { s_Said = true; Say("dev console: the engine's Console class was not found - no console"); } return; }
		engine->ConsoleClass = cls;
		Say("dev console: the game has no console class set - using the engine's own Console class");
	}

	static UFunction* s_SpawnFn = nullptr;
	if (!s_SpawnFn)
		s_SpawnFn = UObject::FindObject<UFunction>("Function Engine.GameplayStatics.SpawnObject");
	UObject* statics = UGameplayStatics::StaticClass() ? UGameplayStatics::StaticClass()->CreateDefaultObject() : nullptr;
	if (!s_SpawnFn || !statics) return;

	struct { UClass* ObjectClass; UObject* Outer; UObject* ReturnValue; } p{ engine->ConsoleClass, vp, nullptr };
	if (!GuardedProcessEvent(statics, s_SpawnFn, &p) || !p.ReturnValue) { Say("dev console: SpawnObject failed"); return; }
	vp->ViewportConsole = static_cast<UConsole*>(p.ReturnValue);
	s_Done = true;
	Say("dev console created (key: the game's own console key, ~)");
}

// Times one game-thread tick job. A job that held the game thread >= 4 ms is logged (at most
// once per job per 30 s) with the PERF-ERROR tag, which the errors-only logger keeps - so a
// player's RVClient_v1.log names whatever still causes a hitch, no -RVVerboseLog needed.
template <typename F>
static void TimedJob(const char* name, F&& job)
{
	LARGE_INTEGER a, b, fq;
	QueryPerformanceCounter(&a);
	job();
	QueryPerformanceCounter(&b);
	QueryPerformanceFrequency(&fq);
	const double ms = (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)fq.QuadPart;
	if (ms < 4.0) return;
	static std::unordered_map<std::string, ULONGLONG> s_LastLog;
	const ULONGLONG t = GetTickCount64();
	ULONGLONG& last = s_LastLog[name];
	if (last && t - last < 30000) return;
	last = t;
	char buf[192];
	_snprintf_s(buf, sizeof(buf), _TRUNCATE, "%s held the game thread %.1f ms", name, ms);
	RVLog::Line("PERF-ERROR", buf);
	RVLog::Flush();
}

// Periodic tick work - kept out of LoadingHookDetour's frame so the __try
// there stays legal (no C++ objects needing unwind in the guarded frame).
// Spectator real HUD: the camera turns with the watched player's (RVSPEC|R, ~30x/sec), eased every frame.
static void SpecRotationLeaf()
{
	__try
	{
		if (!g_SpecBorrowed || !g_SpecPc || !g_SpecRotHave) return;
		FRotator& r = *(FRotator*)((uint8_t*)g_SpecPc + 0x288);   // AController::ControlRotation (protected)
		auto ease = [](float cur, float want) {
			float d = fmodf(want - cur + 540.f, 360.f) - 180.f;
			return cur + d * 0.35f;
		};
		r.Pitch = ease(r.Pitch, g_SpecRotPitch);
		r.Yaw = ease(r.Yaw, g_SpecRotYaw);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { g_SpecRotHave = false; }
}
// A match is loaded: the server's game mode (replicated on the game state) is Battle Royale (1) or
// Playground (2). The main menu, the startup map and a match still loading all count as "not a match",
// so the menu jobs keep running there.
static bool InMatchWorld()
{
	UWorld* w = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
	int mode = 0, team = 0;
	return w && ReadGameModeLeaf(w, ASheikGameStateCommon::StaticClass(), &mode, &team) && mode != 0;
}
// Nothing of ours may touch the world while it is being torn down and travelled. The full client
// has SuppressOurTicksFor in Hook.cpp, which this build does not compile, so this is the same idea
// locally: after a travel is issued, every per-frame job of ours stands down and only the game's own
// tick runs. Leaving a replay without it is what crashed on 2026-10-20 - our spectator tick went on
// reading the world about a second into the travel.
static void QuietOurTicksFor(unsigned long long ms)
{
	const ULONGLONG until = GetTickCount64() + ms;
	if (until > g_TickQuietUntil) g_TickQuietUntil = until;
	// A travel is starting: stop looking at the object array this instant. The world is about
	// to be torn down and FAsyncPurge is about to walk the same objects.
	g_MatchModeScanUntil = 0;
}

static void TickWorkBody(ULONGLONG now)
{
	// The one job that must still run while the world is quiet: it is what issues the travel home.
	// It touches nothing but a console command.
	ReplayLeaveTick();
	ReplayWindowTitleTick();
	ReplayCommandTick();
	ReplayTelemetryTick();
	if (now < g_TickQuietUntil) return;   // a world travel is in flight - hands off
	SpecRotationLeaf();
	SpecKeysTick();
	ReplayPlaybackTick();
	ReplayStartWatchdogTick();
	ReplayCameraTick();
	ReplayFreeCamTick();
	ReplayKeysTick();
	ReplayHudTick();
	static ULONGLONG s_Next = 0;
	static ULONGLONG s_HeartNext = 0;
	// Every 2s: friends list + FriendsManager accounts. ScanHudWidgets is gone - it
	// walked the whole live-object list (2M+ entries in a match) building a name +
	// class-name string per object on the game thread, the "stutter every 2
	// seconds". The two kept here avoid that: InjectBackendFriends uses a per-class
	// cache, EnsureFmAccounts a remembered party manager (see their comments).
	static ULONGLONG s_FriendsNext = 0;
	if (now >= s_FriendsNext && !BisectOff("friends"))
	{
		s_FriendsNext = now + 2000;
		TimedJob("EnsureFmAccounts", [] { EnsureFmAccounts(); });
		TimedJob("InjectBackendFriends", [] { InjectBackendFriends(); });
	}
	if (now >= s_HeartNext)
	{
		s_HeartNext = now + 10000;
		Say("tick heartbeat state=" + std::to_string(g_KickState) +
			" ready=" + (s_LocalCozmoIdReady.load() ? "Y" : "N"));
	}
	TimedJob("PublishVoiceAndPresenceState", [now] { PublishVoiceAndPresenceState(now); }); // voice atomics + Discord presence
	TimedJob("Bridge::Tick", [] { Bridge::Tick(); });
	if (VoiceControls::Enabled() && !g_SpecWnd) SpecClickBlockTick(false);
	// The Servers tab lives in the frontend only. Checking once a second keeps
	// its object scans out of matches without a per-frame world-mode read.
	static ULONGLONG s_NextTabCheck = 0;
	static bool s_TabFrontend = true;
	if (now >= s_NextTabCheck)
	{
		s_NextTabCheck = now + 1000;
		s_TabFrontend = !InMatchWorld();
	}
	if (s_TabFrontend)
	{
#if RVCLIENT_WITH_CONTRIB_MODULES
		TimedJob("CommunityTab::Tick", [] { CommunityTab::Tick(); });
		TimedJob("FrontendTabFix::Tick", [] { FrontendTabFix::Tick(); });
#endif
	}
	TimedJob("LevelDump::Tick", [] { LevelDump::Tick(); });              // dev-only, flag file gated                    // launcher snapshot/state pushes (2s cadence)
	// The periodic jobs (every 0.5 s) run ONE PER FRAME, not all in the same frame: together they could
	// hold the game thread for 20-40 ms (more in a match), felt as a stutter every half second. Jobs that
	// only serve the main menu (title card, battle pass, notices, lobby actors, wallet, frontend data)
	// are skipped while a match map is loaded - they pick up again back in the menu.
	static int s_Step = -1;
	static bool s_InMatch = false;
	if (now >= s_Next)
	{
		s_Next = now + 500;
		s_Step = 0;
		s_InMatch = InMatchWorld();
		if (MatchWorldLeaf()) s_SawMatchWorld = true;
	}
	const bool authed = g_GuestAuthDone.load(std::memory_order_acquire);
	while (s_Step >= 0)
	{
		const int step = s_Step++;
		bool ran = true;
		switch (step)
		{
		case 0: TimedJob("TickNativeSession", [now] { TickNativeSession(now); }); break;
		case 1: TimedJob("LeaveStaleSoloPartyAtLaunch", [] { LeaveStaleSoloPartyAtLaunch(); }); break;
		case 2: if ((ran = authed && !s_InMatch)) TimedJob("TickNativeWallet", [now] { TickNativeWallet(now); }); break;
		case 3: if ((ran = authed)) TimedJob("KickDownloadsTick", [] { KickDownloadsTick(); }); break;
		case 4: if ((ran = authed && !s_InMatch)) TimedJob("TickRetrievalGate", [now] { TickRetrievalGate(now); }); break;
		case 5: if ((ran = authed && !s_InMatch)) TimedJob("TickBattlePassTiers", [now] { TickBattlePassTiers(now); }); break;
		case 6: if ((ran = authed && !s_InMatch)) TimedJob("TickNoticesCarousel", [now] { TickNoticesCarousel(now); }); break;
		case 7: if ((ran = authed && !s_InMatch)) TimedJob("TickTitleCardPreview", [now] { TickTitleCardPreview(now); }); break;
		case 8: if ((ran = authed && !s_InMatch)) TimedJob("TickPartyLobbyActors", [] { TickPartyLobbyActors(); }); break;
		case 9: if ((ran = authed)) TimedJob("ObserveTeammateHud", [] { ObserveTeammateHud(); }); break;
		case 10: if ((ran = authed)) TimedJob("TickSpectatorCamera", [] { TickSpectatorCamera(); }); break;
		case 11: if ((ran = authed)) TimedJob("TickTeammateHudGuard", [now] { TickTeammateHudGuard(now); PadJumpMaster::Tick(now); }); break;
		case 12: if ((ran = authed)) TimedJob("DumpTrailColorScriptsOnce", [] { DumpTrailColorScriptsOnce(); }); break;
		case 13: if ((ran = authed && !s_InMatch)) TimedJob("MaybeRedriveLobbyActors", [now] { MaybeRedriveLobbyActors(now); }); break;
		case 14: if ((ran = authed)) TimedJob("MaybePollPlayAgainKey", [] { MaybePollPlayAgainKey(); }); break;
		case 15: TimedJob("EnsureDevConsole", [now] { EnsureDevConsole(now); TickHostKey(); }); break;
		case 16: if ((ran = authed && s_InMatch)) TimedJob("TickRemoteRedress", [now] { TickRemoteRedress(now); }); break;
		case 17: if ((ran = authed && !s_InMatch)) TimedJob("TickForceCrossplay", [now] { TickForceCrossplay(now); }); break;
		case 18: if ((ran = authed)) TimedJob("TickScriptDump", [now] { TickScriptDump(now); }); break;
		case 19: if ((ran = authed && !s_InMatch)) TimedJob("TickRestrictedUnlock", [] { TickRestrictedUnlock(); }); break;
		case 20: if ((ran = authed)) TimedJob("TickGateProbe", [] { TickGateProbe(); }); break;
		// Runs in the match too: CustomMatch learns it has arrived from the world it is in, and
		// a job that stands down in the match would leave it in Traveling until its timeout fired.
		case 21: if ((ran = authed)) TimedJob("TickCustomMatchRequest", [] { TickCustomMatchRequest(); }); break;
		case 22: if ((ran = authed && !s_InMatch && g_KickState >= 99)) TimedJob("TickRestoreRegularMode", [] { TickRestoreRegularMode(); }); break;
		case 23: if ((ran = authed && !s_InMatch)) TimedJob("ReplayCleanupTick", [] { ReplayCleanupTick(); }); break;
		case 24: if ((ran = authed)) TimedJob("PgQueue::WatchWorld", [] { PgQueue::WatchWorld(); }); break;
		case 25: if ((ran = authed && s_InMatch)) TimedJob("TickPlaygroundBadgeSweep", [now] { TickPlaygroundBadgeSweep(now); }); break;
		case 26: if ((ran = authed)) TimedJob("AutoQueue::Tick", [] { AutoQueue::Tick(); }); break;
		default: s_Step = -1; ran = true; break;
		}
		if (ran) break;   // one job this frame; a skipped one moves straight on to the next
	}
}

static void __fastcall LoadingHookDetour(void* p1, void* p2)
{
	const ULONGLONG now = GetTickCount64();
	InstallEOSLobbyHook();
	InstallProcessEventHook();
	FireDeferredLobbyCallbacks();
	__try { TickWorkBody(now); }
	__except (TickWorkFilter(GetExceptionInformation())) {}
	g_OrigLoadingHook(p1, p2);
}

static void InstallGameThreadHook()
{
	uint8_t* target = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + 0x30A6A50;
	if (MH_CreateHook(target, &LoadingHookDetour,
	                  reinterpret_cast<LPVOID*>(&g_OrigLoadingHook)) == MH_OK &&
	    MH_EnableHook(target) == MH_OK)
		Say("Game-thread tick connected (exe+0x30A6A50)");
	else
		Say("Game-thread tick handler FAILED");
}

// ---------------------------------------------------------------------------
// Worker â€” everything runs off the loader lock on this thread.
// ---------------------------------------------------------------------------
static DWORD WINAPI PatchWorker(LPVOID)
{
	Say("=== PatchClient: minimal auth/callback shim for patched exe ===");
	// Also embeds the version string in Client.dll: the launcher's
	// ReadVersionFromBinary falls back to it when rvclient.version is missing.
	Say(std::string("rVclient Client.dll version ") + RVClient::kVersion + " (" + RVClient::kChannel + ")");
	if (g_ClearedMapOptionsAtLoad)
		Say("game settings: removed the saved map override (LocalMapOptions/GameDefaultMap) that starts a black screen");
	extern LONG CALLBACK PurgeCrashNamerEntry(EXCEPTION_POINTERS*);
	AddVectoredExceptionHandler(1, PurgeCrashNamerEntry);   // names the object if the purge crash recurs

	const MH_STATUS st = MH_Initialize();
	if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED)
	{
		Say("MH_Initialize FAILED - bailing");
		return 0;
	}
#if RVCLIENT_WITH_CONTRIB_MODULES
#endif

	if (!InitSdk())
	{
		Say("InitSdk FAILED - module base/offsets did not resolve; bailing");
		return 0;
	}
	Say("InitSdk ok");

	// Linux launcher: its own lookup of the backend's name (router DNS can be stale), before
	// Cozmo.dll's first request - WineSockFix.cpp. No-op unless RVCLIENT_HOST_OVERRIDE is set.
	WineSockFix::InstallHostOverride();

	// Rewrite the exe's embedded backend URL before Cozmo.dll init reads it.
	PatchBackendUrlLiteral();

	// Cozmo.dll loads during early boot; dxgi's Timer1=2 means we arrive ~2s in. On a PC it is there
	// within seconds; under x86 translation on ARM (DroidDeck / FEX on a phone, 2026-10-14) the engine
	// took over 2 minutes to get there, so wait up to 10 and say so each minute.
	HMODULE cozmo = nullptr;
	for (int i = 0; i < 1200 && !cozmo; ++i) // up to 600s
	{
		cozmo = GetModuleHandleW(L"Cozmo.dll");
		if (!cozmo)
		{
			if (i > 0 && i % 120 == 0) Say("still waiting for Cozmo.dll (" + std::to_string(i / 2) + " s)");
			Sleep(500);
		}
	}
	if (!cozmo) { Say("Cozmo.dll never loaded - bailing"); return 0; }
	Say("Cozmo.dll loaded");

	InstallCozmoLeafHooks(cozmo);
	PadJumpMaster::Install();   // test PCs only (-RVPadJumpMaster)
	InstallPartyTaskHooks();
	InstallGameThreadHook();

	// Voice/chat/bridge stack (ported from the full client). Each is safe to
	// start unconditionally - they read RVVoiceConfig.txt and no-op themselves
	// when voice_enabled=0 / text_chat_enabled=0. DiscordPresence::Start()
	// also owns the pending-join queue the bridge's JOIN| command feeds.
	DiscordPresence::Start();
	StartVoiceThreads();
	TextChat::Start();
	VoiceControls::Start();
	Bridge::Start();
	Say("voice/chat/bridge started");
	return 0;
}

// ---- name the object behind the FAsyncPurge crash ------------------------------------------
//
// The custom-match crash is a double destroy: the engine's purge (FAsyncPurge, exe+0x18060B7 and
// the purge loop at exe+0x1807CBE / exe+0x1807DCD) reaches an object that was already freed. The
// crash reporter's minidump is stack-only, so it never says WHICH object. The allocator's free
// header only overwrites the first 16 bytes, so ClassPrivate (+0x10), NamePrivate (+0x18) and
// OuterPrivate (+0x20) usually survive. This reads them at the fault, logs them, and lets the
// crash continue exactly as before - it never handles or hides the exception.
static bool PurgeReadLeaf(uintptr_t addr, void* out, size_t n)
{
	__try { memcpy(out, reinterpret_cast<const void*>(addr), n); return true; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void PurgeNameInto(uintptr_t obj, char* out, size_t cap)   // may fault: only via PurgeNameLeaf
{
	const std::string s = reinterpret_cast<UObject*>(obj)->GetName();
	strncpy_s(out, cap, s.c_str(), _TRUNCATE);
}

static bool PurgeNameLeaf(uintptr_t obj, char* out, size_t cap)
{
	out[0] = 0;
	__try { PurgeNameInto(obj, out, cap); return out[0] != 0; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static std::string PurgeObjectDescribe(uintptr_t obj)   // C++ objects: no __try in here
{
	struct Raw { uintptr_t vt, flagsIdx, cls, name, outer; } r{};
	if (!PurgeReadLeaf(obj, &r, sizeof(r))) return "unreadable";
	char head[160];
	snprintf(head, sizeof(head), "obj=0x%llx vt=0x%llx flags/idx=0x%llx cls=0x%llx outer=0x%llx",
		(unsigned long long)obj, (unsigned long long)r.vt, (unsigned long long)r.flagsIdx,
		(unsigned long long)r.cls, (unsigned long long)r.outer);
	std::string out = head;
	char nameBuf[256] = {};
	if (PurgeNameLeaf(r.cls, nameBuf, sizeof(nameBuf))) out += std::string(" class='") + nameBuf + "'";
	if (PurgeNameLeaf(obj, nameBuf, sizeof(nameBuf))) out += std::string(" name='") + nameBuf + "'";
	uintptr_t o = r.outer;
	for (int i = 0; o && i < 6; ++i)
	{
		if (!PurgeNameLeaf(o, nameBuf, sizeof(nameBuf))) break;
		out += std::string(" <- '") + nameBuf + "'";
		Raw ro{};
		if (!PurgeReadLeaf(o, &ro, sizeof(ro))) break;
		o = ro.outer;
	}
	return out;
}

static LONG CALLBACK PurgeCrashNamer(EXCEPTION_POINTERS* ep)
{
	static volatile LONG s_once = 0;
	if (!ep || ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
	const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
	const uintptr_t rva = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress) - base;
	const bool inPurge = (rva >= 0x1806000 && rva < 0x1806200) || (rva >= 0x1807C00 && rva < 0x1807E00);
	if (!inPurge || InterlockedExchange(&s_once, 1)) return EXCEPTION_CONTINUE_SEARCH;
	const CONTEXT* c = ep->ContextRecord;
	char where[96];
	snprintf(where, sizeof(where), "exe+0x%llx", (unsigned long long)rva);
	RVLog::Line("PURGE", std::string("double destroy in the engine's purge at ") + where);
	for (uintptr_t cand : { (uintptr_t)c->Rdi, (uintptr_t)c->Rcx, (uintptr_t)c->Rbx })
		if (cand > 0x10000) RVLog::Line("PURGE", "  " + PurgeObjectDescribe(cand));
	RVLog::Flush();
	return EXCEPTION_CONTINUE_SEARCH;   // the crash goes on exactly as before
}
LONG CALLBACK PurgeCrashNamerEntry(EXCEPTION_POINTERS* ep) { return PurgeCrashNamer(ep); }

// ---- free-watch: who destroys a given object first (dev self-test only) ---------------------
//
// The purge crash names WBP_Sheik_Social_Settings_C: that widget is freed once before the purge
// reaches it. A hardware data breakpoint (debug register DR0, write, 8 bytes) on its vtable
// catches every write - each destructor in the chain resets the vtable - and the handler logs the
// thread, the instruction and the return addresses on the stack, then lets execution continue.
// Armed only by the self-test; nothing in a normal session touches the debug registers.
static volatile uintptr_t g_FreeWatchAddr = 0;
static volatile LONG g_FreeWatchHits = 0;

static std::string FreeWatchModule(uintptr_t a)
{
	HMODULE m = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                        reinterpret_cast<LPCWSTR>(a), &m) || !m) return std::string();
	wchar_t path[MAX_PATH] = {};
	GetModuleFileNameW(m, path, MAX_PATH);
	const wchar_t* slash = wcsrchr(path, L'\\');
	const std::wstring file(slash ? slash + 1 : path);
	char off[32];
	snprintf(off, sizeof(off), "+0x%llx", (unsigned long long)(a - reinterpret_cast<uintptr_t>(m)));
	return std::string(file.begin(), file.end()) + off;
}

static uintptr_t FreeWatchReadLeaf(uintptr_t a)
{
	__try { return *reinterpret_cast<const uintptr_t*>(a); }
	__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static LONG CALLBACK FreeWatchHandler(EXCEPTION_POINTERS* ep)
{
	if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
	CONTEXT* c = ep->ContextRecord;
	if (!(c->Dr6 & 1) || !g_FreeWatchAddr) return EXCEPTION_CONTINUE_SEARCH;
	c->Dr6 = 0;
	const LONG hit = InterlockedIncrement(&g_FreeWatchHits);
	if (hit <= 16)
	{
		std::string line = "#" + std::to_string(hit) + " thread " + std::to_string(GetCurrentThreadId()) +
			" at " + FreeWatchModule(c->Rip) + " vtable now 0x";
		char v[24];
		snprintf(v, sizeof(v), "%llx", (unsigned long long)FreeWatchReadLeaf(g_FreeWatchAddr));
		line += v;
		line += " stack:";
		int shown = 0;
		for (int off = 0; off < 0x600 && shown < 18; off += 8)
		{
			const uintptr_t val = FreeWatchReadLeaf(c->Rsp + off);
			const std::string mod = val > 0x10000 ? FreeWatchModule(val) : std::string();
			if (mod.empty()) continue;
			line += " " + mod;
			++shown;
		}
		RVLog::Line("FREEWATCH", line);
		RVLog::Flush();
	}
	return EXCEPTION_CONTINUE_EXECUTION;
}

// Set (or clear, addr = 0) DR0 on every thread of the process. Runs on its own thread, because a
// thread cannot change its own debug registers with SetThreadContext.
static DWORD WINAPI FreeWatchArmThread(LPVOID p)
{
	const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
	const DWORD me = GetCurrentThreadId();
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	if (snap == INVALID_HANDLE_VALUE) return 0;
	THREADENTRY32 te{ sizeof(te) };
	int armed = 0;
	for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
	{
		if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == me) continue;
		HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
		if (!t) continue;
		if (SuspendThread(t) != (DWORD)-1)
		{
			CONTEXT c{};
			c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
			if (GetThreadContext(t, &c))
			{
				c.Dr0 = addr;
				// L0 enable, RW0 = 01 (write), LEN0 = 10 (8 bytes)
				c.Dr7 = addr ? ((c.Dr7 & ~0xF0003ull) | 0x1ull | (0x1ull << 16) | (0x2ull << 18)) : (c.Dr7 & ~0xF0003ull);
				if (SetThreadContext(t, &c)) ++armed;
			}
			ResumeThread(t);
		}
		CloseHandle(t);
	}
	CloseHandle(snap);
	RVLog::Line("FREEWATCH", std::string(addr ? "armed" : "cleared") + " on " + std::to_string(armed) + " thread(s)");
	return 0;
}

static void FreeWatchArm(uintptr_t addr)
{
	static bool handler = false;
	if (!handler) { handler = true; AddVectoredExceptionHandler(1, FreeWatchHandler); }
	g_FreeWatchAddr = addr;
	g_FreeWatchHits = 0;
	if (HANDLE t = CreateThread(nullptr, 0, FreeWatchArmThread, reinterpret_cast<LPVOID>(addr), 0, nullptr))
		CloseHandle(t);
}

// The game writes these two lines into the player's saved Engine.ini when it leaves a match:
//   GameDefaultMap=/Game/Maps/SheikEntry.SheikEntry
//   LocalMapOptions=?game=/Game/Blueprints/Modes/BattleRoyale/SheikGameModeBR_BP.SheikGameModeBR_BP_C
// and on the next start the engine opens the entry map under the Battle Royale game mode - the
// black screen - and the saved GameDefaultMap also overrides a skip-to-main-menu pak. The launcher
// strips them before it starts the game (GameUserConfig.ClearStaleMapOptions), but a game started
// any other way never got that. This is the same rule, run where every start passes: DllMain,
// before the engine has read its config. Kernel32 file calls only, which DllMain allows.
static void ClearStaleMapOptionsAtLoad()
{
	const wchar_t* cmd = GetCommandLineW();
	if (wcsstr(cmd, L"-nullrhi") || wcsstr(cmd, L"-RVInstance=")) return;   // a dedicated server
	wchar_t base[MAX_PATH] = {};
	if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH)) return;
	const std::wstring path = std::wstring(base) + L"\\Rumbleverse\\Saved\\Config\\WindowsClient\\Engine.ini";

	HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	std::string text;
	LARGE_INTEGER size{};
	if (GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < (1 << 20))
	{
		text.resize(static_cast<size_t>(size.QuadPart));
		DWORD got = 0;
		if (!ReadFile(h, &text[0], static_cast<DWORD>(text.size()), &got, nullptr)) text.clear();
		text.resize(got);
	}
	CloseHandle(h);
	if (text.empty()) return;

	std::string kept;
	bool dropped = false;
	size_t pos = 0;
	while (pos < text.size())
	{
		size_t end = text.find('\n', pos);
		end = (end == std::string::npos) ? text.size() : end + 1;
		const std::string line = text.substr(pos, end - pos);
		pos = end;
		const size_t first = line.find_first_not_of(" \t");
		const std::string t = first == std::string::npos ? std::string() : line.substr(first);
		const bool isOverride = _strnicmp(t.c_str(), "LocalMapOptions=", 16) == 0 ||
		                        _strnicmp(t.c_str(), "GameDefaultMap=", 15) == 0;
		if (isOverride)
		{
			const std::string value = t.substr(t.find('=') + 1);
			if (value.find_first_not_of(" \t\r\n") != std::string::npos) { dropped = true; continue; }
		}
		kept += line;
	}
	if (!dropped) return;
	CopyFileW(path.c_str(), (path + L".blackscreen-backup").c_str(), FALSE);
	h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	DWORD wrote = 0;
	WriteFile(h, kept.data(), static_cast<DWORD>(kept.size()), &wrote, nullptr);
	CloseHandle(h);
	g_ClearedMapOptionsAtLoad = true;   // logged once the log is up
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH)
	{
		DisableThreadLibraryCalls(hModule);
		ClearStaleMapOptionsAtLoad();
		CreateThread(nullptr, 0, PatchWorker, nullptr, 0, nullptr);
	}
	else if (reason == DLL_PROCESS_DETACH)
	{
		Bridge::Stop();
		StopVoiceThreads();
		DiscordPresence::Stop();
	}
	return TRUE;
}
