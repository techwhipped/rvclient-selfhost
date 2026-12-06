// CommunityTab.h - the rVclient tab in the frontend tab bar.
//
// Adds one native tab (WBP_Sheik_Tab_Persistent) as the second tab from the
// left and hosts the account and server page on the persistent screen's
// Root_Overlay. The backend session uses the account token beside the game
// executable. All UI work runs on the game thread from Tick().
#pragma once

#include "SDK.h"

namespace CommunityTab
{
	// Called from the per-frame tick dispatch in Hook.cpp (game thread).
	void Tick();

	// Called from the ProcessEvent hook for every dispatched UFunction.
	// Returns true when the call must be suppressed (the native tab handler for
	// the rVclient tab is redirected to our own screen).
	bool OnProcessEvent(CG::UObject* Object, CG::UFunction* Function, void* Parms);

	// The account's matchmaking ping ceiling, shown in Settings > Game.
	// 0 means the backend default (160 ms).
	int GetMaxPingMs();
	void SetMaxPingMs(int Ms);
	bool GetJoinInProgress();
	void SetJoinInProgressPref(bool On);

	// IPv6 travel (2026-11-23). PatchClient turns it on once net.DisableIPv6 is 0 on a PC with a global IPv6
	// address; the tab then tells the backend so matchmaking may hand out a server's IPv6 address. A failed
	// IPv6 join turns it off for the rest of the session (the next ping report says so).
	void SetGameIpv6(bool On);
	bool GameIpv6();
	void NoteIpv6JoinFailed();
	// The server list's main address ("ip:port", IPv4) of the server that also answers on Ip:Port (an IPv6 address
	// without brackets); "" when the list does not know it.
	std::string PrimaryEndpointFor(const std::string& Ip, int Port);
	// A server address behind anycast DDoS protection (server list "anycast", 2026-11-27): ICMP to it is answered by the
	// protection's nearest location, so pings must use the game port instead.
	bool IsAnycastIp(const std::string& Ip);
}
