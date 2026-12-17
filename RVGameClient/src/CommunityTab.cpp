// CommunityTab.cpp - the Servers tab: an rVclient server browser in the frontend.
//
// The tab is a real WBP_Sheik_Tab_Persistent: the persistent tab manager's own
// SetTabList adds it after the native tabs, so every native tab keeps its
// index. Selecting it shows a dedicated host screen with the Servers page (see
// "Server page" below and ServerBrowserModel). The launcher protocol session
// (protocol 2 over the launcher's own WebSocket address) stays open on its own
// threads.
#include "pch.h"
#include "CommunityTab.h"
#include "Logger.h"
#include "ServerBrowserModel.h"
#include "ServerProbe.h"

#include "SDK/WBP_Sheik_Button_Classes.h"
#include "SDK/WBP_Sheik_ButtonAction_Classes.h"
#include "SDK/WBP_Sheik_ComboBox_Classes.h"
#include "SDK/WBP_Sheik_Image_Classes.h"
#include "SDK/WBP_Sheik_ScreenSettings_Classes.h"
#include "SDK/WBP_Sheik_MultiToggle_Classes.h"
#include "SDK/WBP_Sheik_ScrollableVerticalList_Classes.h"
#include "SDK/WBP_Sheik_Social_PlayerInfo_Classes.h"
#include "SDK/WBP_Sheik_Social_PlayerListSeparator_Classes.h"
#include "SDK/WBP_Sheik_Settings_DescriptionPanel_Classes.h"
#include "SDK/UMG_Classes.h"
#include "SDK/Engine_Classes.h"
#include "SDK/Sheik_Classes.h"
#include "SDK/IGUserInterface_Classes.h"

#include <winhttp.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace CG;

// Resolved once in PatchClient.cpp. The tab signs in to the launcher protocol
// with the same account the game authenticated, and writes a chosen match
// config through the same engine-allocated FString path the mode commit uses.
const std::wstring& ResolvedGuestName();
const std::wstring& ResolvedLauncherToken();
bool SetEngineFString(void* fstr, const wchar_t* text, int32_t len);

namespace
{
	// ---------------------------------------------------------------- live pointers
	// Same liveness pattern as FrontendPanelsUI: hold the object index and serial
	// so a recycled address is never treated as the same widget.
	struct FLive
	{
		UObject* Pointer = nullptr;
		int32_t Index = -1;
		int32_t Serial = 0;

		void Set(UObject* Object)
		{
			Pointer = Object;
			Index = Object ? Object->InternalIndex : -1;
			auto* Item = Index >= 0 ? UObject::GetGlobalObjects().GetItemByIndex(Index) : nullptr;
			Serial = Item && Item->Object == Object ? Item->SerialNumber : 0;
		}

		UObject* Get() const
		{
			auto* Item = Index >= 0 ? UObject::GetGlobalObjects().GetItemByIndex(Index) : nullptr;
			return Item && Item->Object == Pointer && Item->SerialNumber == Serial &&
				!Item->IsUnreachable() && !Item->IsPendingKill() ? Pointer : nullptr;
		}

		template <class T>
		T* GetAs() const { return static_cast<T*>(Get()); }
	};

	// ---------------------------------------------------------------- backend state
	using UiServer = ServerBrowserModel::GameServer;

	// The gather path's status for this player: how many people wait with them,
	// how many the match takes, and when it launches. Pushed by the launcher
	// protocol; it carries no server address.
	struct QueueStatus
	{
		bool Active = false;
		std::string State;   // waiting, planned, launching, placed
		std::string Mode;
		std::string Why;     // the planner's reason for waiting, when it gives one
		std::string Region;
		int Players = 0;
		int Target = 0;
		int WaitSec = 0;
		int LaunchIn = -1;
		int NextLobbyIn = -1;   // why = match-running: seconds until the running match there is likely over
	};

	struct Snapshot
	{
		bool LoginDone = false;
		bool LoginOk = false;
		bool Connected = false;
		int Id = 0;
		std::string User;
		std::string Error;
		std::string Status;
		int TotalPlayers = 0;
		bool HaveAccount = false;
		bool HaveServers = false;
		ServerBrowserModel::Account Account;
		std::vector<ServerBrowserModel::PrivateOption> PrivateStatus;
		std::vector<UiServer> Servers;
		QueueStatus Queue;
		uint32_t Version = 0;
	};

	std::mutex g_StateMx;
	Snapshot g_State;
	std::atomic<uint32_t> g_StateVersion{ 0 };
	std::atomic<bool> g_WorkerStarted{ false };

	void PublishLogin(bool Ok, int Id, const std::string& User, const std::string& Error)
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		g_State.LoginDone = true;
		g_State.LoginOk = Ok;
		g_State.Connected = Ok;
		g_State.Id = Id;
		g_State.User = User;
		g_State.Error = Error;
		// A new session starts with no queue status; the backend pushes a fresh
		// one if this account still has a ticket.
		g_State.Queue = QueueStatus{};
		if (!Ok && !Error.empty())
			g_State.Status = Error;
		g_State.Version = ++g_StateVersion;
	}

	void PublishConnected(bool Connected)
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		g_State.Connected = Connected;
		g_State.Version = ++g_StateVersion;
	}

	void PublishAccount(ServerBrowserModel::Account Account)
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		g_State.Account = std::move(Account);
		g_State.HaveAccount = true;
		g_State.Version = ++g_StateVersion;
	}

	void PublishPrivateStatus(std::vector<ServerBrowserModel::PrivateOption> Status)
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		g_State.PrivateStatus = std::move(Status);
		g_State.Version = ++g_StateVersion;
	}

	// Carry a ping through a list refresh only while it describes the same route.
	void PublishServers(std::vector<UiServer> Servers, int TotalPlayers)
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		for (UiServer& New : Servers)
			for (const UiServer& Old : g_State.Servers)
				if (Old.Ip == New.Ip && Old.Port == New.Port && Old.Anycast == New.Anycast &&
					Old.PortHidden == New.PortHidden && Old.PingMs >= 0 &&
					std::equal(Old.Endpoints.begin(), Old.Endpoints.end(), New.Endpoints.begin(), New.Endpoints.end(),
						[](const auto& A, const auto& B) { return A.Ip == B.Ip && A.Port == B.Port; }))
				{
					New.PingMs = Old.PingMs;
					break;
				}
		g_State.Servers = std::move(Servers);
		g_State.TotalPlayers = TotalPlayers;
		g_State.HaveServers = true;
		g_State.Version = ++g_StateVersion;
	}

	void PublishStatus(const std::string& Status)
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		g_State.Status = Status;
		g_State.Version = ++g_StateVersion;
	}

	void PublishQueueStatus(QueueStatus Queue)
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		g_State.Queue = std::move(Queue);
		g_State.Version = ++g_StateVersion;
	}

	std::string EndpointKey(const std::string& Ip, int Port);

	struct MeasuredPing
	{
		std::string Key;
		int Ms = -1;
		std::string Method;
		bool Anycast = false;
		bool PortHidden = false;
	};

	// The pings are keyed by endpoint ("ip:port", "[ipv6]:port"). A row keeps
	// the best of all its endpoints; the backend does the same for the party.
	void PublishPings(const std::vector<MeasuredPing>& Pings)
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		for (UiServer& S : g_State.Servers)
		{
			int Best = -1;
			for (const MeasuredPing& P : Pings)
			{
				if (P.Ms < 0 || P.Anycast != S.Anycast || P.PortHidden != S.PortHidden) continue;
				bool Match = false;
				for (const ServerBrowserModel::Endpoint& E : S.Endpoints)
					if (EndpointKey(E.Ip, E.Port) == P.Key) { Match = true; break; }
				if (!Match && EndpointKey(S.Ip, S.Port) == P.Key) Match = true;
				if (Match && (Best < 0 || P.Ms < Best)) Best = P.Ms;
			}
			S.PingMs = Best;
		}
		g_State.Version = ++g_StateVersion;
	}

	// The page changes the account before the backend confirms it, so the
	// list reacts at once. The next region_info replaces the guess.
	template <class F>
	void EditAccount(F&& Edit)
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		Edit(g_State.Account);
		g_State.Version = ++g_StateVersion;
	}

	// Can the game travel over IPv6 right now? (2026-11-23, tested end to end: with the engine's
	// net.DisableIPv6 set to 0 the game opens an IPv6 and an IPv4 socket per connection and joins either.)
	// 1 = PatchClient set the cvar because this PC has a global IPv6 address; -1 = an IPv6 join failed this
	// session, so we stay on IPv4 until the game restarts; 0 = not set up (no IPv6 on this PC).
	std::atomic<int> g_GameIpv6{ 0 };
	bool GameSupportsIPv6()
	{
		return g_GameIpv6.load() == 1;
	}

	// "ip:port" for the backend's per-server ping map. An IPv6 address is
	// bracketed so the port is unambiguous.
	std::string EndpointKey(const std::string& Ip, int Port)
	{
		const bool V6 = Ip.find(':') != std::string::npos && (Ip.empty() || Ip.front() != '[');
		return (V6 ? "[" + Ip + "]" : Ip) + ":" + std::to_string(Port);
	}

	Snapshot CopyState()
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		return g_State;
	}

	// ---------------------------------------------------------------- tiny JSON
	void SkipWs(const std::string& J, size_t& P)
	{
		while (P < J.size() && (J[P] == ' ' || J[P] == '\t' || J[P] == '\r' || J[P] == '\n'))
			++P;
	}

	bool ParseString(const std::string& J, size_t& P, std::string& Out)
	{
		SkipWs(J, P);
		if (P >= J.size() || J[P] != '"')
			return false;
		++P;
		Out.clear();
		while (P < J.size())
		{
			char C = J[P++];
			if (C == '"')
				return true;
			if (C != '\\')
			{
				Out.push_back(C);
				continue;
			}
			if (P >= J.size())
				return false;
			char E = J[P++];
			switch (E)
			{
			case 'n': Out.push_back('\n'); break;
			case 'r': Out.push_back('\r'); break;
			case 't': Out.push_back('\t'); break;
			case 'b': Out.push_back('\b'); break;
			case 'f': Out.push_back('\f'); break;
			case 'u':
			{
				// Server names and labels are ASCII. Keep the escape readable
				// rather than decoding a surrogate pair for a prototype.
				if (P + 4 <= J.size())
					P += 4;
				break;
			}
			default: Out.push_back(E); break;
			}
		}
		return false;
	}

	// Finds "key" at or after From. Keys inside strings are not skipped; the
	// messages here are flat enough that the first match is the field.
	size_t FindKey(const std::string& J, const char* Key, size_t From = 0)
	{
		const std::string Needle = std::string("\"") + Key + "\"";
		size_t At = J.find(Needle, From);
		if (At == std::string::npos)
			return At;
		At += Needle.size();
		SkipWs(J, At);
		if (At < J.size() && J[At] == ':')
			++At;
		return At;
	}

	bool FieldString(const std::string& J, const char* Key, std::string& Out, size_t From = 0)
	{
		size_t P = FindKey(J, Key, From);
		if (P == std::string::npos)
			return false;
		return ParseString(J, P, Out);
	}

	bool FieldInt(const std::string& J, const char* Key, int& Out, size_t From = 0)
	{
		size_t P = FindKey(J, Key, From);
		if (P == std::string::npos)
			return false;
		SkipWs(J, P);
		bool Neg = false;
		if (P < J.size() && J[P] == '-') { Neg = true; ++P; }
		if (P >= J.size() || J[P] < '0' || J[P] > '9')
			return false;
		int V = 0;
		while (P < J.size() && J[P] >= '0' && J[P] <= '9')
			V = V * 10 + (J[P++] - '0');
		Out = Neg ? -V : V;
		return true;
	}

	bool FieldBool(const std::string& J, const char* Key, bool& Out, size_t From = 0)
	{
		size_t P = FindKey(J, Key, From);
		if (P == std::string::npos)
			return false;
		SkipWs(J, P);
		if (J.compare(P, 4, "true") == 0) { Out = true; return true; }
		if (J.compare(P, 5, "false") == 0) { Out = false; return true; }
		return false;
	}

	// Splits an array of flat objects. The objects here carry no nested arrays
	// or objects, so brace depth is enough.
	std::vector<std::string> ObjectArray(const std::string& J, const char* Key)
	{
		std::vector<std::string> Out;
		size_t P = FindKey(J, Key);
		if (P == std::string::npos)
			return Out;
		SkipWs(J, P);
		if (P >= J.size() || J[P] != '[')
			return Out;
		++P;
		while (P < J.size())
		{
			SkipWs(J, P);
			if (P < J.size() && J[P] == ']')
				break;
			if (P < J.size() && J[P] == ',') { ++P; continue; }
			if (P >= J.size() || J[P] != '{') { ++P; continue; }
			const size_t Start = P;
			int Depth = 0;
			bool InString = false;
			while (P < J.size())
			{
				char C = J[P++];
				if (InString)
				{
					if (C == '\\' && P < J.size()) ++P;
					else if (C == '"') InString = false;
					continue;
				}
				if (C == '"') { InString = true; continue; }
				if (C == '{') ++Depth;
				else if (C == '}')
				{
					--Depth;
					if (Depth == 0)
					{
						Out.push_back(J.substr(Start, P - Start));
						break;
					}
				}
			}
		}
		return Out;
	}

	// The value of a key at the top level of an object. Nested objects reuse
	// key names (region_info's community servers carry "region" too), so a
	// plain first-match search can read the wrong one.
	size_t TopKey(const std::string& J, const char* Key)
	{
		const std::string Needle = std::string("\"") + Key + "\"";
		int Depth = 0;
		bool InString = false;
		for (size_t P = 0; P < J.size(); ++P)
		{
			const char C = J[P];
			if (InString)
			{
				if (C == '\\') ++P;
				else if (C == '"') InString = false;
				continue;
			}
			if (C == '{' || C == '[') { ++Depth; continue; }
			if (C == '}' || C == ']') { --Depth; continue; }
			if (C != '"')
				continue;
			if (Depth == 1 && J.compare(P, Needle.size(), Needle) == 0)
			{
				size_t At = P + Needle.size();
				SkipWs(J, At);
				if (At < J.size() && J[At] == ':')
				{
					++At;
					SkipWs(J, At);
					return At;
				}
			}
			InString = true;
		}
		return std::string::npos;
	}

	bool TopString(const std::string& J, const char* Key, std::string& Out)
	{
		size_t P = TopKey(J, Key);
		return P != std::string::npos && ParseString(J, P, Out);
	}

	bool TopBool(const std::string& J, const char* Key, bool& Out)
	{
		const size_t P = TopKey(J, Key);
		if (P == std::string::npos)
			return false;
		if (J.compare(P, 4, "true") == 0) { Out = true; return true; }
		if (J.compare(P, 5, "false") == 0) { Out = false; return true; }
		return false;
	}

	int TopInt(const std::string& J, const char* Key, int Fallback)
	{
		const size_t P = TopKey(J, Key);
		if (P == std::string::npos)
			return Fallback;
		const std::string Wrapped = "{\"v\":" + J.substr(P, 16) + "}";
		int V = Fallback;
		FieldInt(Wrapped, "v", V);
		return V;
	}

	// The raw text of a top-level object or array value.
	std::string TopSlice(const std::string& J, const char* Key)
	{
		size_t P = TopKey(J, Key);
		if (P == std::string::npos || P >= J.size() || (J[P] != '{' && J[P] != '['))
			return {};
		const size_t Start = P;
		int Depth = 0;
		bool InString = false;
		for (; P < J.size(); ++P)
		{
			const char C = J[P];
			if (InString)
			{
				if (C == '\\') ++P;
				else if (C == '"') InString = false;
				continue;
			}
			if (C == '"') InString = true;
			else if (C == '{' || C == '[') ++Depth;
			else if ((C == '}' || C == ']') && --Depth == 0)
				return J.substr(Start, P - Start + 1);
		}
		return {};
	}

	std::vector<std::string> TopObjects(const std::string& J, const char* Key)
	{
		const std::string Slice = TopSlice(J, Key);
		return Slice.empty() ? std::vector<std::string>{} : ObjectArray("{\"a\":" + Slice + "}", "a");
	}

	std::vector<std::string> TopStrings(const std::string& J, const char* Key)
	{
		std::vector<std::string> Out;
		const std::string Slice = TopSlice(J, Key);
		for (size_t P = 0; P < Slice.size(); ++P)
			if (Slice[P] == '"')
			{
				std::string V;
				if (!ParseString(Slice, P, V))
					break;
				Out.push_back(V);
				--P;
			}
		return Out;
	}

	std::string JsonEscape(const std::string& V)
	{
		std::string Out;
		for (char C : V)
		{
			if (C == '"' || C == '\\') Out += '\\';
			if ((unsigned char)C >= 0x20) Out += C;
		}
		return Out;
	}

	std::string WideToUtf8(const std::wstring& W)
	{
		if (W.empty())
			return {};
		const int Size = WideCharToMultiByte(CP_UTF8, 0, W.c_str(),
			static_cast<int>(W.size()), nullptr, 0, nullptr, nullptr);
		if (Size <= 0)
			return {};
		std::string Out(static_cast<size_t>(Size), '\0');
		WideCharToMultiByte(CP_UTF8, 0, W.c_str(), static_cast<int>(W.size()),
			Out.data(), Size, nullptr, nullptr);
		return Out;
	}

	// The launcher protocol address. The a backend needs no argument.
	// A launcher on another backend passes its own address in
	// RVCLIENT_LAUNCHER_URL (environment) or -RVLauncherUrl= (command line);
	// the game API and the launcher protocol are different ports there.
	struct LauncherEndpoint
	{
		std::wstring Host = L"127.0.0.1";   // self-host build: your own launcher service (the launcher passes -RVLauncherUrl)
		INTERNET_PORT Port = 7778;
		std::wstring Path = L"/";
		bool Secure = false;
	};

	LauncherEndpoint GetLauncherEndpoint()
	{
		static const LauncherEndpoint Endpoint = [] {
			LauncherEndpoint E;
			std::wstring Url;
			wchar_t Buffer[512] = {};
			const DWORD Size = GetEnvironmentVariableW(L"RVCLIENT_LAUNCHER_URL",
				Buffer, static_cast<DWORD>(std::size(Buffer)));
			if (Size > 0 && Size < std::size(Buffer))
				Url.assign(Buffer, Size);
			if (Url.empty())
			{
				const std::wstring Command(GetCommandLineW() ? GetCommandLineW() : L"");
				const std::wstring Needle = L"-RVLauncherUrl=";
				const size_t At = Command.find(Needle);
				if (At != std::wstring::npos)
				{
					const size_t Start = At + Needle.size();
					const size_t End = Command.find_first_of(L" \t", Start);
					Url = Command.substr(Start,
						End == std::wstring::npos ? std::wstring::npos : End - Start);
				}
			}
			if (Url.rfind(L"wss://", 0) == 0)
				Url = Url.substr(6);
			else if (Url.rfind(L"ws://", 0) == 0)
			{
				E.Secure = false;
				Url = Url.substr(5);
			}
			const size_t Slash = Url.find(L'/');
			const std::wstring Authority =
				Slash == std::wstring::npos ? Url : Url.substr(0, Slash);
			if (Slash != std::wstring::npos)
				E.Path = Url.substr(Slash);
			if (E.Path.empty())
				E.Path = L"/";
			const size_t Colon = Authority.rfind(L':');
			if (Colon != std::wstring::npos)
			{
				E.Host = Authority.substr(0, Colon);
				const int Port = _wtoi(Authority.c_str() + Colon + 1);
				if (Port > 0 && Port < 65536)
					E.Port = static_cast<INTERNET_PORT>(Port);
			}
			else if (!Authority.empty())
				E.Host = Authority;
			if (E.Host.empty())
				E.Host = L"127.0.0.1";
			return E;
		}();
		return Endpoint;
	}

	// ---------------------------------------------------------------- websocket client
	class WsSession
	{
	public:
		~WsSession() { Close(); }

		bool Open()
		{
			const LauncherEndpoint Endpoint = GetLauncherEndpoint();
			RVLog::Line("RVTAB", std::string("WS open ") + (Endpoint.Secure ? "wss" : "ws") +
				"://" + WideToUtf8(Endpoint.Host) + ":" + std::to_string(Endpoint.Port) +
				WideToUtf8(Endpoint.Path));
			Session = WinHttpOpen(L"RVClientInDLL/0.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
				WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
			if (!Session)
				return Fail("WinHttpOpen");
			WinHttpSetTimeouts(Session, 5000, 10000, 10000, 20000);

			Connect = WinHttpConnect(Session, Endpoint.Host.c_str(), Endpoint.Port, 0);
			if (!Connect)
				return Fail("WinHttpConnect");

			Request = WinHttpOpenRequest(Connect, L"GET", Endpoint.Path.c_str(), nullptr,
				WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
				Endpoint.Secure ? WINHTTP_FLAG_SECURE : 0);
			if (!Request)
				return Fail("WinHttpOpenRequest");

			if (!WinHttpSetOption(Request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0))
				return Fail("WinHttpSetOption");

			if (!WinHttpSendRequest(Request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
				WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
				return Fail("WinHttpSendRequest");
			if (!WinHttpReceiveResponse(Request, nullptr))
				return Fail("WinHttpReceiveResponse");

			Socket = WinHttpWebSocketCompleteUpgrade(Request, 0);
			if (!Socket)
				return Fail("WinHttpWebSocketCompleteUpgrade");
			return true;
		}

		bool Send(const std::string& Text)
		{
			if (!Socket)
			{
				LastError = "websocket not open";
				return false;
			}
			const DWORD R = WinHttpWebSocketSend(Socket, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
				(PVOID)Text.data(), (DWORD)Text.size());
			if (R != ERROR_SUCCESS)
			{
				LastError = "websocket send " + std::to_string(R);
				return false;
			}
			return true;
		}

		// Reads one complete text message. Every frame is logged with its full
		// body, so a live session is a complete record of the protocol.
		bool Receive(std::string& Out)
		{
			Out.clear();
			if (!Socket)
				return false;
			char Buffer[16384];
			for (;;)
			{
				DWORD Read = 0;
				WINHTTP_WEB_SOCKET_BUFFER_TYPE Type = WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE;
				const DWORD R = WinHttpWebSocketReceive(Socket, Buffer, sizeof(Buffer), &Read, &Type);
				if (R != ERROR_SUCCESS)
				{
					LastError = "websocket receive " + std::to_string(R);
					return false;
				}
				if (Type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE)
				{
					LastError = "websocket closed";
					return false;
				}
				Out.append(Buffer, Read);
				if (Type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE)
					return true;
				// Fragments: keep reading until the message completes.
			}
		}

		void Close()
		{
			if (Socket)
			{
				WinHttpWebSocketClose(Socket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
				WinHttpCloseHandle(Socket);
				Socket = nullptr;
			}
			if (Request) { WinHttpCloseHandle(Request); Request = nullptr; }
			if (Connect) { WinHttpCloseHandle(Connect); Connect = nullptr; }
			if (Session) { WinHttpCloseHandle(Session); Session = nullptr; }
		}

		std::string LastError;

	private:
		bool Fail(const char* What)
		{
			LastError = std::string(What) + " failed (" + std::to_string(GetLastError()) + ")";
			Close();
			return false;
		}

		HINTERNET Session = nullptr;
		HINTERNET Connect = nullptr;
		HINTERNET Request = nullptr;
		HINTERNET Socket = nullptr;
	};

	bool WaitHello(WsSession& Ws)
	{
		for (int I = 0; I < 5; ++I)
		{
			std::string Msg;
			if (!Ws.Receive(Msg))
				return false;
			std::string Type;
			if (FieldString(Msg, "type", Type) && Type == "hello")
				return true;
		}
		return false;
	}

	// Performs hello + login. Returns true when the account is signed in.
	bool Login(WsSession& Ws, const std::string& User, const std::string& Token, int& Id, std::string& Error)
	{
		if (!Ws.Open() || !WaitHello(Ws))
		{
			Error = Ws.LastError.empty() ? "no hello" : Ws.LastError;
			RVLog::Line("RVTAB", "WS open/hello failed: " + Error);
			return false;
		}
		RVLog::Line("RVTAB", "WS hello ok");

		std::string Body = "{\"type\":\"login\",\"username\":\"" + User +
			"\",\"token\":\"" + Token + "\",\"machine\":\"rvclient-dll\"}";
		RVLog::Line("RVTAB", "WS login sent for " + User);
		if (!Ws.Send(Body))
		{
			Error = Ws.LastError;
			RVLog::Line("RVTAB", "WS login send failed: " + Error);
			return false;
		}

		for (int I = 0; I < 40; ++I)
		{
			std::string Msg;
			if (!Ws.Receive(Msg))
			{
				Error = Ws.LastError;
				RVLog::Line("RVTAB", "WS login receive failed: " + Error);
				return false;
			}
			std::string Type;
			if (!FieldString(Msg, "type", Type))
				continue;
			if (Type == "login_ok")
			{
				FieldInt(Msg, "id", Id);
				RVLog::Line("RVTAB", "WS login ok id=" + std::to_string(Id));
				return true;
			}
			if (Type == "auth_error" || Type == "login_unknown" || Type == "error")
			{
				if (!FieldString(Msg, "error", Error) || Error.empty())
					Error = Type;
				RVLog::Line("RVTAB", "WS login rejected: " + Error);
				return false;
			}
			// server_catalog, friends_list, pending_requests and similar
			// pushes arrive between login and the reply. Keep reading.
		}
		Error = "login reply timeout";
		return false;
	}

	// ---------------------------------------------------------------- backend session
	// One WebSocket session stays open. A reader thread takes every message;
	// this thread sends the queued commands and polls the server status, every
	// 4 s while the Server page is open and every 8 s otherwise.
	std::mutex g_CmdMx;
	std::deque<std::string> g_Commands;
	std::atomic<bool> g_PageOpenFlag{ false };
	std::atomic<bool> g_StatusWanted{ false };
	// Older community backends answer the tab's measured server pings and the
	// max-ping setting with "Unknown message type". The tab keeps working; it
	// stops sending those two messages and never shows the error. Region pings
	// and the per-server preferences are older backend messages and keep flowing.
	std::atomic<bool> g_OptionalBackend{ true };
	// Incremented by every region_info the backend sends. A queued server
	// switch waits for a reply newer than the request, not just for the
	// account's region to happen to equal the target.
	std::atomic<unsigned long long> g_RegionInfoSeq{ 0 };

	bool IsOptionalCommand(const std::string& Json)
	{
		static const char* kOptional[] = { "server_pings", "set_max_ping", "set_join_in_progress" };
		for (const char* Type : kOptional)
			if (Json.find(std::string("\"type\":\"") + Type + "\"") != std::string::npos)
				return true;
		return false;
	}

	void QueueCommand(const std::string& Json)
	{
		if (!g_OptionalBackend && IsOptionalCommand(Json))
			return;
		std::lock_guard<std::mutex> Lock(g_CmdMx);
		g_Commands.push_back(Json);
	}

	UiServer ParseServer(const std::string& Obj, uint64_t Now)
	{
		UiServer S;
		FieldString(Obj, "label", S.Label);
		FieldString(Obj, "name", S.Mode);
		if (S.Label.empty())
			S.Label = S.Mode;
		FieldString(Obj, "status", S.State);
		FieldString(Obj, "ip", S.Ip);
		FieldInt(Obj, "port", S.Port);
		for (const std::string& E : TopObjects(Obj, "endpoints"))
		{
			ServerBrowserModel::Endpoint Ep;
			FieldString(E, "ip", Ep.Ip);
			FieldInt(E, "port", Ep.Port);
			if (!Ep.Ip.empty() && Ep.Port > 0) S.Endpoints.push_back(Ep);
		}
		if (S.Endpoints.empty() && !S.Ip.empty() && S.Port > 0)
			S.Endpoints.push_back({ S.Ip, S.Port });
		FieldString(Obj, "region", S.Region);
		FieldString(Obj, "region_name", S.RegionName);
		FieldString(Obj, "hosted", S.Hosted);
		FieldString(Obj, "host", S.Host);
		FieldString(Obj, "owner", S.Owner);
		FieldString(Obj, "kit", S.Kit);
		FieldBool(Obj, "kit_outdated", S.KitOutdated);
		FieldBool(Obj, "spectatable", S.Spectatable);
		FieldInt(Obj, "players", S.Players);
		FieldBool(Obj, "in_match", S.InMatch);
		bool B = false;
		if (FieldBool(Obj, "direct_join", B))
			S.DirectJoin = B ? 1 : 0;
		if (FieldBool(Obj, "port_hidden", B))
			S.PortHidden = B;
		if (FieldBool(Obj, "anycast", B))
			S.Anycast = B;
		if (FieldBool(Obj, "lobby_open", B))
			S.LobbyOpen = B ? 1 : 0;
		FieldInt(Obj, "launch_in", S.LaunchIn);
		FieldInt(Obj, "lobby_players", S.LobbyPlayers);
		FieldInt(Obj, "match_players", S.MatchPlayers);
		const std::string Match = TopSlice(Obj, "match");
		if (!Match.empty() && Match[0] == '{')
		{
			S.HasMatch = true;
			FieldInt(Match, "elapsed", S.MatchElapsed);
			FieldInt(Match, "ring", S.MatchRing);
			FieldInt(Match, "rings", S.MatchRings);
			FieldInt(Match, "final_in", S.MatchFinalIn);
			FieldInt(Match, "alive", S.MatchAlive);
		}
		S.FetchedAtMs = Now;
		return S;
	}

	ServerBrowserModel::Account ParseAccount(const std::string& Msg)
	{
		ServerBrowserModel::Account A;
		TopString(Msg, "region", A.Region);
		for (const std::string& Obj : TopObjects(Msg, "regions"))
		{
			ServerBrowserModel::RegionOption R;
			FieldString(Obj, "key", R.Key);
			FieldString(Obj, "name", R.Name);
			FieldString(Obj, "hosted", R.Hosted);
			if (!R.Key.empty())
				A.Regions.push_back(R);
		}
		for (const std::string& Obj : TopObjects(Msg, "communityServers"))
		{
			ServerBrowserModel::CommunityOption C;
			FieldString(Obj, "key", C.Key);
			FieldString(Obj, "name", C.Name);
			FieldString(Obj, "region", C.Region);
			FieldString(Obj, "regionName", C.RegionName);
			FieldString(Obj, "address", C.Address);
			FieldString(Obj, "kit", C.Kit);
			FieldString(Obj, "owner", C.Owner);
			FieldBool(Obj, "kitOutdated", C.KitOutdated);
			if (!C.Key.empty())
				A.Community.push_back(C);
		}
		for (const std::string& Obj : TopObjects(Msg, "privateServers"))
		{
			ServerBrowserModel::PrivateOption P;
			FieldString(Obj, "key", P.Key);
			FieldString(Obj, "name", P.Name);
			FieldString(Obj, "address", P.Address);
			FieldBool(Obj, "network", P.Network);
			P.Configs = TopStrings(Obj, "modes");
			if (!P.Key.empty())
				A.Private.push_back(P);
		}
		A.Hidden = TopStrings(Msg, "hiddenServers");
		A.Favorites = TopStrings(Msg, "favoriteRegions");
		bool B = false;
		A.OfficialOnly = TopBool(Msg, "officialOnly", B) && B;
		A.RequireUpdated = !(TopBool(Msg, "requireUpdated", B) && !B);
		// Missing key, or an older backend, means the player is willing - which is how it
		// behaved before there was a choice.
		A.JoinInProgress = !(TopBool(Msg, "joinInProgress", B) && !B);
		TopString(Msg, "latestKit", A.LatestKit);
		// 0 (or a missing key, or null) means the backend's 160 ms default.
		A.MaxPingMs = TopInt(Msg, "maxPingMs", 0);
		if (A.MaxPingMs < 0)
			A.MaxPingMs = 0;
		const std::string Leader = TopSlice(Msg, "leader");
		if (!Leader.empty() && Leader[0] == '{')
		{
			TopString(Leader, "name", A.LeaderName);
			TopString(Leader, "region", A.LeaderRegion);
		}
		return A;
	}

	std::vector<ServerBrowserModel::PrivateOption> ParsePrivateServers(const std::string& Msg)
	{
		std::vector<ServerBrowserModel::PrivateOption> Out;
		for (const std::string& Obj : TopObjects(Msg, "servers"))
		{
			ServerBrowserModel::PrivateOption P;
			TopString(Obj, "id", P.Id);
			TopString(Obj, "name", P.Name);
			TopString(Obj, "ownerName", P.OwnerName);
			TopString(Obj, "address", P.Address);
			TopBool(Obj, "isOwner", P.IsOwner);
			TopBool(Obj, "network", P.Network);
			P.HaveStatus = true;
			for (const std::string& Inst : TopObjects(Obj, "servers"))
			{
				ServerBrowserModel::PrivateMode M;
				TopString(Inst, "config", M.Config);
				TopBool(Inst, "off", M.Off);
				TopBool(Inst, "alive", M.Alive);
				TopBool(Inst, "joinable", M.Joinable);
				M.Players = TopInt(Inst, "players", 0);
				P.Modes.push_back(M);
			}
			Out.push_back(P);
		}
		return Out;
	}

	void HandleBackendMessage(const std::string& Msg)
	{
		std::string Type;
		if (!TopString(Msg, "type", Type))
			return;
		if (Type == "server_status")
		{
			const uint64_t Now = GetTickCount64();
			std::vector<UiServer> Servers;
			for (const std::string& Obj : TopObjects(Msg, "servers"))
			{
				UiServer S = ParseServer(Obj, Now);
				if (!S.Ip.empty() && S.Port > 0)
					Servers.push_back(std::move(S));
			}
			static bool s_Listed = false;
			if (!s_Listed)
			{
				s_Listed = true;
				RVLog::Line("RVTAB", "server_status: " + std::to_string(Servers.size()) + " servers");
				for (const UiServer& S : Servers)
					RVLog::Line("RVTAB", "server '" + S.Label + "' mode='" + S.Mode +
						"' region=" + S.Region + " state=" + S.State + " hosted=" + S.Hosted +
						" host='" + S.Host + "' players=" + std::to_string(S.Players) +
						" in_match=" + (S.InMatch ? "1" : "0") +
						" lobby_open=" + std::to_string(S.LobbyOpen) +
						" launch_in=" + std::to_string(S.LaunchIn) +
						" match=" + (S.HasMatch ? "1" : "0"));
			}
			PublishServers(std::move(Servers), TopInt(Msg, "total_players", 0));
		}
		else if (Type == "region_info")
		{
			g_RegionInfoSeq.fetch_add(1, std::memory_order_relaxed);
			ServerBrowserModel::Account A = ParseAccount(Msg);
			std::string Hidden;
			for (const std::string& Key : A.Hidden)
				Hidden += (Hidden.empty() ? "" : ",") + Key;
			RVLog::Line("RVTAB", "region_info: region=" + A.Region + " regions=" +
				std::to_string(A.Regions.size()) + " community=" + std::to_string(A.Community.size()) +
				" private=" + std::to_string(A.Private.size()) + " favorites=" +
				std::to_string(A.Favorites.size()) + " hidden=" + std::to_string(A.Hidden.size()) +
				" hiddenKeys=[" + Hidden + "]" +
				" officialOnly=" + (A.OfficialOnly ? "1" : "0") + " requireUpdated=" +
				(A.RequireUpdated ? "1" : "0") + (A.LeaderName.empty() ? "" : " leader=" + A.LeaderName));
			static bool s_RegionsLogged = false;
			if (!s_RegionsLogged && !A.Regions.empty())
			{
				s_RegionsLogged = true;
				std::string Regions;
				for (const ServerBrowserModel::RegionOption& R : A.Regions)
					Regions += (Regions.empty() ? "" : ", ") + R.Key + "=" + R.Name +
						(R.Hosted.empty() ? "" : " (" + R.Hosted + ")");
				RVLog::Line("RVTAB", "regions: " + Regions);
			}
			PublishAccount(std::move(A));
		}
		else if (Type == "private_servers")
			PublishPrivateStatus(ParsePrivateServers(Msg));
		else if (Type == "queue_status")
		{
			QueueStatus Q;
			TopString(Msg, "state", Q.State);
			Q.Active = !Q.State.empty() && Q.State != "idle";
			TopString(Msg, "mode", Q.Mode);
			TopString(Msg, "why", Q.Why);
			TopString(Msg, "region", Q.Region);
			Q.Players = TopInt(Msg, "players", 0);
			Q.Target = TopInt(Msg, "target", 0);
			Q.WaitSec = TopInt(Msg, "wait_sec", -1);
			if (Q.WaitSec < 0)
				Q.WaitSec = TopInt(Msg, "waitSec", 0);
			Q.LaunchIn = TopInt(Msg, "launch_in", -1);
			if (Q.LaunchIn < 0)
				Q.LaunchIn = TopInt(Msg, "launchIn", -1);
			Q.NextLobbyIn = TopInt(Msg, "next_lobby_in", -1);
			RVLog::Line("RVTAB", "queue_status: state=" + Q.State + " players=" +
				std::to_string(Q.Players) + " target=" + std::to_string(Q.Target) +
				" launch_in=" + std::to_string(Q.LaunchIn) +
				(Q.Why.empty() ? "" : " why=" + Q.Why));
			PublishQueueStatus(std::move(Q));
		}
		else if (Type == "max_ping")
		{
			int Ms = TopInt(Msg, "ms", 0);
			if (Ms < 0)
				Ms = 0;
			EditAccount([Ms](ServerBrowserModel::Account& A) { A.MaxPingMs = Ms; });
		}
		else if (Type == "join_in_progress")
		{
			bool B = false;
			const bool On = !(TopBool(Msg, "enabled", B) && !B);   // missing key = on
			EditAccount([On](ServerBrowserModel::Account& A) { A.JoinInProgress = On; });
		}
		else if (Type == "error")
		{
			std::string Error;
			TopString(Msg, "error", Error);
			RVLog::Line("RVTAB", "backend error: " + Error);
			if (Error.find("Unknown message type") != std::string::npos)
			{
				// An older backend does not know the optional messages. Keep
				// the tab usable and quiet instead of showing its refusal.
				if (g_OptionalBackend.exchange(false))
					RVLog::Line("RVTAB", "older backend: measured ping and max-ping messages off");
				return;
			}
			PublishStatus(Error.find("region") != std::string::npos
				? "That server can't be chosen: " + Error : Error);
		}
	}

	// Runs Work(0..Count-1) on at most MaxWorkers threads and joins them before
	// returning, so a shared result vector can be filled in place.
	template <class F>
	void RunParallel(int Count, int MaxWorkers, F&& Work)
	{
		if (Count <= 0)
			return;
		std::atomic<int> Next{ 0 };
		const int Workers = (std::min)(Count, MaxWorkers);
		std::vector<std::thread> Threads;
		Threads.reserve(Workers);
		for (int I = 0; I < Workers; ++I)
			Threads.emplace_back([&Next, Count, &Work]()
			{
				for (;;)
				{
					const int Index = Next.fetch_add(1);
					if (Index >= Count)
						break;
					Work(Index);
				}
			});
		for (std::thread& T : Threads)
			T.join();
	}

	// Measures every server endpoint, reports each official region's best ping
	// for the older region-based choice, and reports the real per-server pings
	// for the server-centric planner. ICMP goes to the box the player will join,
	// not to an Amazon region endpoint, so routing and peering are measured
	// directly. ICMP is per address, so one probe covers every port on a box; the
	// game-port handshake is the fallback only when ICMP gets no answer at all.
	// A round runs every 15 seconds, eight probes at a time.
	void RunPingLoop()
	{
		for (;;)
		{
			struct PingTarget
			{
				std::string Key;
				std::string Ip;
				int Port = 0;
				int IpIndex = -1;
				bool StandIn = false;   // the port is a stand-in: ICMP only, never a UDP probe (2026-11-26)
				bool Anycast = false;   // DDoS-protected address: ICMP says nothing about the box - game port only (2026-11-27)
			};
			std::vector<PingTarget> Targets;
			std::vector<std::string> Ips;
			std::vector<bool> IpAnycast;   // per Ips entry: never ICMP it
			{
				std::lock_guard<std::mutex> Lock(g_StateMx);
				for (const UiServer& S : g_State.Servers)
				{
					const bool StandIn = S.PortHidden;
					const bool Anycast = S.Anycast;
					auto Add = [&Targets, &Ips, &IpAnycast, StandIn, Anycast](const std::string& Ip, int Port)
					{
						if (Ip.empty() || Ip == "127.0.0.1" || Port <= 0)
							return;
						const std::string Key = EndpointKey(Ip, Port);
						for (const PingTarget& T : Targets)
							if (T.Key == Key)
								return;
						int IpIndex = -1;
						for (size_t I = 0; I < Ips.size(); ++I)
							if (Ips[I] == Ip)
							{
								IpIndex = (int)I;
								break;
							}
						if (IpIndex < 0)
						{
							IpIndex = (int)Ips.size();
							Ips.push_back(Ip);
							IpAnycast.push_back(false);
						}
						if (Anycast)
							IpAnycast[IpIndex] = true;
						Targets.push_back({ Key, Ip, Port, IpIndex, StandIn, Anycast });
					};
					if (S.Endpoints.empty())
						Add(S.Ip, S.Port);
					else
						for (const ServerBrowserModel::Endpoint& E : S.Endpoints)
							Add(E.Ip, E.Port);
				}
			}
			if (Targets.empty())
			{
				Sleep(2000);
				continue;
			}

			std::vector<int> IpMs(Ips.size(), -1);
			RunParallel((int)Ips.size(), 8, [&IpMs, &Ips, &IpAnycast](int Index)
			{
				if (IpAnycast[Index])
					return;   // answered by the protection's nearest location, not the box
				IpMs[Index] = RV::ServerProbe::Icmp(Ips[Index], 5, 230, 800);
			});

			std::vector<MeasuredPing> Pings(Targets.size());
			RunParallel((int)Targets.size(), 8, [&Pings, &Targets, &IpMs](int Index)
			{
				const PingTarget& T = Targets[Index];
				MeasuredPing& P = Pings[Index];
				P.Key = T.Key;
				P.Anycast = T.Anycast;
				P.PortHidden = T.StandIn;
				// IPv6: only the game port's own answer counts (see ServerProbe::Endpoint) - matchmaking puts a
				// player on an IPv6 address only when it has a number for it.
				if (T.IpIndex >= 0 && IpMs[T.IpIndex] >= 0 && T.Ip.find(':') == std::string::npos)
				{
					P.Ms = IpMs[T.IpIndex];
					P.Method = "icmp";
					return;
				}
				// A stand-in port has nothing behind it: a UDP probe there only shows up in the port trap.
				if (T.StandIn)
					return;
				const int Ms = RV::ServerProbe::Udp(T.Ip, T.Port, 5, 230, 800);
				if (Ms >= 0)
				{
					P.Ms = Ms;
					P.Method = "udp";
				}
			});
			PublishPings(Pings);

			std::string Body;
			{
				std::lock_guard<std::mutex> Lock(g_StateMx);
				for (const ServerBrowserModel::RegionOption& R : g_State.Account.Regions)
				{
					int Best = -1;
					for (const UiServer& S : g_State.Servers)
						if (S.Region == R.Key && S.Hosted != "community" && S.PingMs >= 0 &&
							(Best < 0 || S.PingMs < Best))
							Best = S.PingMs;
					if (Best < 0)
						continue;
					Body += std::string(Body.empty() ? "" : ",") + "\"" + JsonEscape(R.Key) +
						"\":" + std::to_string(Best);
				}
			}
			if (!Body.empty())
				QueueCommand("{\"type\":\"region_pings\",\"pings\":{" + Body + "}}");

			std::string ServerBody;
			for (const MeasuredPing& P : Pings)
			{
				if (P.Ms < 0)
					continue;
				ServerBody += std::string(ServerBody.empty() ? "" : ",") + "\"" + JsonEscape(P.Key) +
					"\":{\"rtt\":" + std::to_string(P.Ms) +
					",\"method\":\"" + P.Method + "\"}";
			}
			if (!ServerBody.empty())
				QueueCommand("{\"type\":\"server_pings\",\"game\":true,\"ipv6\":" +
					std::string(GameSupportsIPv6() ? "true" : "false") + ",\"pings\":{" + ServerBody + "}}");
			Sleep(15000);
		}
	}

	void RunBackendWorker()
	{
		// The launcher hands the game the account name (-RVGuestName) and its
		// token (RVCLIENT_LOGIN_TOKEN); the tab uses the same pair to open the
		// launcher protocol session, so the region it sets is the account's.
		const std::string User = WideToUtf8(ResolvedGuestName());
		const std::string Token = WideToUtf8(ResolvedLauncherToken());
		RVLog::Line("RVTAB", "backend worker: username " +
			std::string(User.empty() ? "missing" : "found") + ", launcher token " +
			(Token.empty() ? "missing" : "found"));
		if (User.empty() || Token.empty())
		{
			PublishLogin(false, 0, User,
				"Start the game from the signed-in launcher to use the Servers tab");
			return;
		}
		std::thread(RunPingLoop).detach();

		int Failures = 0;
		for (;;)
		{
			WsSession Ws;
			int Id = 0;
			std::string Error;
			if (!Login(Ws, User, Token, Id, Error))
			{
				PublishLogin(false, 0, User, Error);
				Sleep((DWORD)(std::min)(30000, 3000 * ++Failures));
				continue;
			}
			Failures = 0;
			PublishLogin(true, Id, User, "");

			std::atomic<bool> Alive{ true };
			std::thread Reader([&]()
			{
				std::string Msg;
				while (Alive.load() && Ws.Receive(Msg))
					HandleBackendMessage(Msg);
				Alive.store(false);
			});

			bool SendOk = Ws.Send("{\"type\":\"get_region\"}") &&
				Ws.Send("{\"type\":\"get_server_status\"}") &&
				Ws.Send("{\"type\":\"get_private_servers\"}");
			ULONGLONG NextStatus = GetTickCount64() + 4000;
			ULONGLONG NextSlow = GetTickCount64() + 30000;
			while (SendOk && Alive.load())
			{
				std::deque<std::string> Batch;
				{
					std::lock_guard<std::mutex> Lock(g_CmdMx);
					Batch.swap(g_Commands);
				}
				for (const std::string& Cmd : Batch)
				{
					RVLog::Line("RVTAB", "backend send " + Cmd.substr(0, 160));
					if (!(SendOk = Ws.Send(Cmd)))
						break;
				}
				const ULONGLONG Now = GetTickCount64();
				if (SendOk && (Now >= NextStatus || g_StatusWanted.exchange(false)))
				{
					SendOk = Ws.Send("{\"type\":\"get_server_status\"}");
					NextStatus = Now + (g_PageOpenFlag.load() ? 4000 : 8000);
				}
				if (SendOk && Now >= NextSlow)
				{
					SendOk = Ws.Send("{\"type\":\"get_region\"}") &&
						Ws.Send("{\"type\":\"get_private_servers\"}");
					NextSlow = Now + 30000;
				}
				Sleep(100);
			}
			Alive.store(false);
			Ws.Close();
			Reader.join();
			// The reader thread writes LastError while it runs, so the field is
			// read only after the join.
			RVLog::Line("RVTAB", "backend session ended: " + Ws.LastError);
			PublishConnected(false);
			Sleep(3000);
		}
	}

	void StartBackend()
	{
		if (g_WorkerStarted.exchange(true))
			return;
		std::thread(RunBackendWorker).detach();
	}

	void RequestSetRegion(const std::string& Key)
	{
		if (Key.empty())
			return;
		QueueCommand("{\"type\":\"set_region\",\"region\":\"" + JsonEscape(Key) + "\"}");
		// Ask for the region behind the set. The commands are sent in order, so
		// the reply is produced after the backend has applied the selection.
		QueueCommand("{\"type\":\"get_region\"}");
		g_StatusWanted.store(true);
	}

	void RequestFavoriteOrder(const std::vector<std::string>& Keys)
	{
		std::string List;
		for (const std::string& K : Keys)
			List += std::string(List.empty() ? "" : ",") + "\"" + JsonEscape(K) + "\"";
		QueueCommand("{\"type\":\"set_favorite_order\",\"keys\":[" + List + "]}");
		EditAccount([&](ServerBrowserModel::Account& A) { A.Favorites = Keys; });
	}

	void RequestServerHidden(const std::string& Key, bool Hidden)
	{
		QueueCommand("{\"type\":\"set_server_hidden\",\"key\":\"" + JsonEscape(Key) +
			"\",\"hidden\":" + (Hidden ? "true" : "false") + "}");
		EditAccount([&](ServerBrowserModel::Account& A)
		{
			auto It = std::find(A.Hidden.begin(), A.Hidden.end(), Key);
			if (Hidden && It == A.Hidden.end())
				A.Hidden.push_back(Key);
			else if (!Hidden && It != A.Hidden.end())
				A.Hidden.erase(It);
		});
	}

	// Community servers: used, up-to-date ones only, or never.
	void RequestCommunityPolicy(bool OfficialOnly, bool RequireUpdated)
	{
		QueueCommand(std::string("{\"type\":\"set_official_only\",\"enabled\":") +
			(OfficialOnly ? "true" : "false") + "}");
		QueueCommand(std::string("{\"type\":\"set_require_updated\",\"enabled\":") +
			(RequireUpdated ? "true" : "false") + "}");
		EditAccount([&](ServerBrowserModel::Account& A)
		{
			A.OfficialOnly = OfficialOnly;
			A.RequireUpdated = RequireUpdated;
		});
	}

	// The Settings > Game row sends the matchmaking ping ceiling. 0 sends null:
	// the backend's 160 ms default. The backend stores it on the account, so the
	// choice follows the player to every PC; region_info confirms it.
	// Whether matchmaking may drop this player into a match that is already running, as a bot
	// takeover, or should only ever put them on a barge. The backend stores it on the account, so
	// the choice follows the player to every PC; region_info confirms it.
	void SetJoinInProgress(bool On)
	{
		QueueCommand(std::string("{\"type\":\"set_join_in_progress\",\"enabled\":") +
			(On ? "true" : "false") + "}");
		EditAccount([On](ServerBrowserModel::Account& A) { A.JoinInProgress = On; });
		RVLog::Line("RVTAB", std::string("join matches in progress ") + (On ? "on" : "off"));
	}

	void SetMaxPing(int Ms)
	{
		if (Ms < 0)
			Ms = 0;
		QueueCommand(std::string("{\"type\":\"set_max_ping\",\"ms\":") +
			(Ms > 0 ? std::to_string(Ms) : std::string("null")) + "}");
		EditAccount([Ms](ServerBrowserModel::Account& A) { A.MaxPingMs = Ms; });
		RVLog::Line("RVTAB", "max ping " +
			(Ms > 0 ? std::to_string(Ms) + " ms" : std::string("default (160 ms)")));
	}

	// The account with each private server's live status merged in.
	//
	// region_info lists every private box the backend knows about, including
	// other players' VPN addresses (privateOnNetwork, network: true). Those are
	// reachable but not shared with this account and must not appear. The
	// private_servers reply is the authoritative own-plus-shared list, so a
	// region entry without a matching entry there is dropped. No reply yet
	// means no private rows, which is the safe direction.
	ServerBrowserModel::Account MergedAccount(const Snapshot& S)
	{
		ServerBrowserModel::Account A = S.Account;
		std::vector<ServerBrowserModel::PrivateOption> Visible;
		for (ServerBrowserModel::PrivateOption& P : A.Private)
		{
			bool HaveAccess = false;
			for (const ServerBrowserModel::PrivateOption& St : S.PrivateStatus)
			{
				const bool Same = (!St.Id.empty() && (P.Key == "private:" + St.Id || P.Key == St.Id ||
					P.Key.find(St.Id) != std::string::npos)) ||
					(!St.Name.empty() && St.Name == P.Name && St.Address == P.Address);
				if (!Same)
					continue;
				HaveAccess = St.IsOwner || !St.Network;
				if (!HaveAccess)
					break;
				P.Id = St.Id;
				P.OwnerName = St.OwnerName;
				P.IsOwner = St.IsOwner;
				P.Network = St.Network;
				P.HaveStatus = true;
				P.Modes = St.Modes;
				break;
			}
			if (HaveAccess)
				Visible.push_back(std::move(P));
		}
		A.Private = std::move(Visible);
		return A;
	}

	// ---------------------------------------------------------------- widget helpers
	constexpr int kMaxDepth = 24;
	const char* const kTabLabel = "Servers";
	const wchar_t* const kTabLabelW = L"Servers";

	bool IsLiveObject(UObject* Object)
	{
		// Pointers read out of widget memory can be anything, and the check
		// dereferences the object. A bad value has to answer false, not fault:
		// the caller runs inside the game's own tab selection path. The read
		// helper cannot guard this part because IsLiveObject itself holds no
		// C++ object, so the whole validation is guarded here.
		__try
		{
			if (!Object || Object->InternalIndex < 0)
				return false;
			auto* Item = UObject::GetGlobalObjects().GetItemByIndex(Object->InternalIndex);
			return Item && Item->Object == Object && !Item->IsUnreachable() && !Item->IsPendingKill();
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	UWidget* FindDescendantByName(UWidget* Root, const std::string& Name, int Depth = 0)
	{
		if (!Root || Depth > kMaxDepth)
			return nullptr;
		if (Root->GetName() == Name)
			return Root;
		if (Root->IsA(UPanelWidget::StaticClass()))
		{
			TArray<UWidget*> Children = static_cast<UPanelWidget*>(Root)->GetAllChildren();
			for (int32_t I = 0; I < Children.Count(); ++I)
				if (UWidget* Found = FindDescendantByName(Children[I], Name, Depth + 1))
					return Found;
		}
		else if (Root->IsA(UUserWidget::StaticClass()))
		{
			UUserWidget* Nested = static_cast<UUserWidget*>(Root);
			if (Nested->WidgetTree && Nested->WidgetTree->RootWidget)
				if (UWidget* Found = FindDescendantByName(Nested->WidgetTree->RootWidget, Name, Depth + 1))
					return Found;
		}
		return nullptr;
	}

	UKismetTextLibrary* TextLib();

	std::string TextToString(const FText& Text)
	{
		UKismetTextLibrary* KTL = TextLib();
		if (!KTL)
			return std::string();
		// An empty text comes back with no buffer, and FString::ToString
		// does not check for that.
		FString Value = KTL->Conv_TextToString(Text);
		if (Value.Count() <= 0 || !Value.Data())
			return std::string();
		return Value.ToString();
	}

	int32_t FindAnyPropertyOffset(UClass* Class, const char* PropertyName)
	{
		for (UClass* C = Class; C; C = static_cast<UClass*>(C->SuperField))
		{
			for (UField* F = C->Children; F; F = F->Next)
			{
				if (!F->Class || F->GetName() != PropertyName)
					continue;
				if (F->Class->GetName().find("Property") == std::string::npos)
					continue;
				return *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(F) + 0x44);
			}
		}
		return -1;
	}

	int32_t FindPropertyOffset(UClass* Class, const char* PropertyName)
	{
		for (UClass* C = Class; C; C = static_cast<UClass*>(C->SuperField))
		{
			for (UField* F = C->Children; F; F = F->Next)
			{
				if (!F->Class || F->GetName() != PropertyName)
					continue;
				if (F->Class->GetName().find("TextProperty") == std::string::npos)
					continue;
				return *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(F) + 0x44);
			}
		}
		return -1;
	}

	UWidget* FindFirstTextBlock(UWidget* Root, int Depth = 0);
	std::string TabVisibleLabel(UWidget* Tab);

	// Blueprint variables live in UStruct::ChildProperties (FField), not in
	// the UField Children list. Walk that chain for the tab and manager.
	void DumpFFields(UStruct* Struct, const char* Tag)
	{
		if (!Struct)
			return;
		uint8_t* F = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(Struct) + 0x50);
		int Count = 0;
		for (; F && Count < 200; F = *reinterpret_cast<uint8_t**>(F + 0x8), ++Count)
		{
			FName* Name = reinterpret_cast<FName*>(F + 0x10);
			uint8_t* FieldClass = *reinterpret_cast<uint8_t**>(F);
			FName* TypeName = FieldClass ? reinterpret_cast<FName*>(FieldClass) : nullptr;
			const int32_t Off = *reinterpret_cast<int32_t*>(F + 0x44);
			RVLog::Line("RVTAB", std::string(Tag) + " " + Name->GetName() + " [" +
				(TypeName ? TypeName->GetName() : "?") + "] +0x" + std::to_string(Off));
		}
	}

	int ScanManagerArraysLeaf(UObject* Manager, UObject** Tabs, int TabCount,
		char* Out, int Cap)
	{
		__try
		{
			int Len = 0, Found = 0;
			uint8_t* Base = reinterpret_cast<uint8_t*>(Manager);
			for (size_t Off = 0; Off < 0x2000; Off += 8)
			{
				uint8_t* P = *reinterpret_cast<uint8_t**>(Base + Off);
				if (!P) continue;
				const int32_t Num = *reinterpret_cast<int32_t*>(P + 8);
				const int32_t Max = *reinterpret_cast<int32_t*>(P + 12);
				if (Num < 4 || Num > 16 || Max < Num || Max > 128) continue;
				uint8_t** Data = *reinterpret_cast<uint8_t***>(P);
				if (!Data) continue;
				int Hits = 0;
				for (int i = 0; i < Num && i < 16; ++i)
					for (int t = 0; t < TabCount; ++t)
						if (Data[i] == reinterpret_cast<uint8_t*>(Tabs[t]))
						{
							++Hits;
							break;
						}
				if (Hits > 0 && Len + 96 < Cap)
				{
					Len += snprintf(Out + Len, Cap - Len,
						"off=0x%llx num=%d max=%d hits=%d; ",
						(unsigned long long)Off, Num, Max, Hits);
					++Found;
				}
			}
			return Found;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	}

	void DumpTabLayout(UHorizontalBox* Box, UClass* TabClass, UWidget* Manager)
	{
		if (!Box || !TabClass)
			return;
		RVLog::Line("RVTAB", "=== tab manager scan ===");

		if (Manager)
		{
			UObject* Tabs[8] = {};
			int Count = 0;
			TArray<UWidget*> Kids = Box->GetAllChildren();
			for (int32_t I = 0; I < Kids.Count() && Count < 8; ++I)
				if (Kids[I] && Kids[I]->Class &&
					Kids[I]->Class->GetName() == "WBP_Sheik_Tab_Persistent_C")
					Tabs[Count++] = Kids[I];
			char Buf[1024] = {};
			const int Found = ScanManagerArraysLeaf(Manager, Tabs, Count, Buf, sizeof(Buf));
			RVLog::Line("RVTAB", std::string("MGR array candidates found=") +
				std::to_string(Found) + " " + std::string(Buf));
		}

		// Candidate tab-content fields. The tab Blueprint stores its screen
		// binding in one of these; log type and value so the registry path can
		// be reproduced.
		TArray<UWidget*> AllTabs = Box->GetAllChildren();
		for (int32_t I = 0; I < AllTabs.Count() && I < 8; ++I)
		{
			UWidget* Tab = AllTabs[I];
			if (!Tab || !Tab->Class)
				continue;
			for (const char* Prop : { "Content", "ContentLayer", "PropertyPath",
				"SlotWidgetName", "WidgetName", "SharedMetaDataIndex", "TabIndex" })
			{
				const int32_t Off = FindAnyPropertyOffset(Tab->Class, Prop);
				if (Off < 0 || Off > 0x4000)
					continue;
				const UField* Fld = nullptr;
				for (UClass* C = Tab->Class; C && !Fld; C = static_cast<UClass*>(C->SuperField))
					for (UField* F = C->Children; F; F = F->Next)
						if (F->Class && F->GetName() == Prop)
							{ Fld = F; break; }
				const std::string PClass = Fld && Fld->Class ? Fld->Class->GetName() : "?";
				std::string Value = "?";
				if (PClass.find("ObjectProperty") != std::string::npos ||
					PClass.find("ClassProperty") != std::string::npos)
				{
					UObject* Obj = *reinterpret_cast<UObject**>(reinterpret_cast<char*>(Tab) + Off);
					Value = (Obj && IsLiveObject(Obj)) ? (Obj->GetName() + " (" +
						(Obj->Class ? Obj->Class->GetName() : "?") + ")") : "null";
				}
				else if (PClass.find("StrProperty") != std::string::npos ||
					PClass.find("NameProperty") != std::string::npos)
				{
					FString* S = reinterpret_cast<FString*>(reinterpret_cast<char*>(Tab) + Off);
					Value = S->Data() ? std::string(S->Data(), S->Data() + S->Count()) : "null";
				}
				else if (PClass.find("IntProperty") != std::string::npos)
					Value = std::to_string(*reinterpret_cast<int32_t*>(reinterpret_cast<char*>(Tab) + Off));
				RVLog::Line("RVTAB", "tabprop " + std::to_string(I) + " " + Prop +
					" [" + PClass + "] +0x" + std::to_string(Off) + " = " + Value);
			}
		}

		TArray<UWidget*> Children = Box->GetAllChildren();
		for (int32_t I = 0; I < Children.Count() && I < 8; ++I)
		{
			UWidget* Tab = Children[I];
			if (!Tab)
				continue;
			RVLog::Line("RVTAB", "tab[" + std::to_string(I) + "] " + Tab->GetName() +
				" class=" + (Tab->Class ? Tab->Class->GetName() : "?"));
			for (const char* Prop : { "TabLabel", "SavedLabelTxt" })
			{
				const int32_t Off = FindPropertyOffset(Tab->Class, Prop);
				if (Off < 0 || Off > 0x4000)
					continue;
				const FText& Value = *reinterpret_cast<FText*>(reinterpret_cast<char*>(Tab) + Off);
				RVLog::Line("RVTAB", std::string("  ") + Prop + "='" + TextToString(Value) + "'");
			}
			UUserWidget* TabWidget = static_cast<UUserWidget*>(Tab);
			UWidget* Text = TabWidget->WidgetTree && TabWidget->WidgetTree->RootWidget
				? FindFirstTextBlock(TabWidget->WidgetTree->RootWidget) : nullptr;
			if (Text && Text->IsA(UTextBlock::StaticClass()))
			{
				UTextBlock* Block = static_cast<UTextBlock*>(Text);
				RVLog::Line("RVTAB", "  textblock " + Block->GetName() + "='" +
					TextToString(Block->Text) + "'");
			}
		}
		RVLog::Line("RVTAB", "=== end tab layout ===");
	}

	UWidget* FindFirstTextBlock(UWidget* Root, int Depth)
	{
		if (!Root || Depth > kMaxDepth)
			return nullptr;
		if (Root->IsA(UTextBlock::StaticClass()))
			return Root;
		if (Root->IsA(UPanelWidget::StaticClass()))
		{
			TArray<UWidget*> Children = static_cast<UPanelWidget*>(Root)->GetAllChildren();
			for (int32_t I = 0; I < Children.Count(); ++I)
				if (UWidget* Found = FindFirstTextBlock(Children[I], Depth + 1))
					return Found;
		}
		else if (Root->IsA(UUserWidget::StaticClass()))
		{
			UUserWidget* Nested = static_cast<UUserWidget*>(Root);
			if (Nested->WidgetTree && Nested->WidgetTree->RootWidget)
				if (UWidget* Found = FindFirstTextBlock(Nested->WidgetTree->RootWidget, Depth + 1))
					return Found;
		}
		return nullptr;
	}

	UWidget* FindDescendantByClass(UWidget* Root, const std::string& ClassName, int Depth = 0)
	{
		if (!Root || Depth > kMaxDepth)
			return nullptr;
		if (Root->Class && Root->Class->GetName() == ClassName)
			return Root;
		if (Root->IsA(UPanelWidget::StaticClass()))
		{
			TArray<UWidget*> Children = static_cast<UPanelWidget*>(Root)->GetAllChildren();
			for (int32_t I = 0; I < Children.Count(); ++I)
				if (UWidget* Found = FindDescendantByClass(Children[I], ClassName, Depth + 1))
					return Found;
		}
		else if (Root->IsA(UUserWidget::StaticClass()))
		{
			UUserWidget* Nested = static_cast<UUserWidget*>(Root);
			if (Nested->WidgetTree && Nested->WidgetTree->RootWidget)
				if (UWidget* Found = FindDescendantByClass(Nested->WidgetTree->RootWidget, ClassName, Depth + 1))
					return Found;
		}
		return nullptr;
	}

	UWidget* FindDescendantIsA(UWidget* Root, UClass* Want, int Depth = 0)
	{
		if (!Root || !Want || Depth > kMaxDepth)
			return nullptr;
		if (Root->IsA(Want))
			return Root;
		if (Root->IsA(UPanelWidget::StaticClass()))
		{
			TArray<UWidget*> Children = static_cast<UPanelWidget*>(Root)->GetAllChildren();
			for (int32_t I = 0; I < Children.Count(); ++I)
				if (UWidget* Hit = FindDescendantIsA(Children[I], Want, Depth + 1))
					return Hit;
		}
		else if (Root->IsA(UUserWidget::StaticClass()))
		{
			UUserWidget* UW = static_cast<UUserWidget*>(Root);
			if (UW->WidgetTree && UW->WidgetTree->RootWidget)
				return FindDescendantIsA(UW->WidgetTree->RootWidget, Want, Depth + 1);
		}
		return nullptr;
	}

	void CollectByClass(UWidget* Root, const std::string& ClassName, std::vector<UWidget*>& Out, int Depth = 0)
	{
		if (!Root || Depth > kMaxDepth)
			return;
		if (Root->Class && Root->Class->GetName() == ClassName)
			Out.push_back(Root);
		if (Root->IsA(UPanelWidget::StaticClass()))
		{
			TArray<UWidget*> Children = static_cast<UPanelWidget*>(Root)->GetAllChildren();
			for (int32_t I = 0; I < Children.Count(); ++I)
				CollectByClass(Children[I], ClassName, Out, Depth + 1);
		}
		else if (Root->IsA(UUserWidget::StaticClass()))
		{
			UUserWidget* Nested = static_cast<UUserWidget*>(Root);
			if (Nested->WidgetTree && Nested->WidgetTree->RootWidget)
				CollectByClass(Nested->WidgetTree->RootWidget, ClassName, Out, Depth + 1);
		}
	}

	UClass* FindClassByName(const char* Name);

	// A visible instance is preferred. Returns null when the class is loaded
	// but no instance is on screen, so the caller can retry later instead of
	// attaching the tab to a preloaded hidden frontend.
	UObject* FindVisibleLiveByClass(const char* ClassName)
	{
		// Blueprint classes live under a package path, so the short-name lookup is the reliable
		// one. It is cached (FindClassByName); the full-name FindClass it used to try first was a
		// second walk of the whole object array on every call.
		UClass* Wanted = FindClassByName(ClassName);
		if (!Wanted)
			return nullptr;

		auto& Objects = UObject::GetGlobalObjects();
		UObject* First = nullptr;
		for (int32_t I = 0; I < Objects.Count(); ++I)
		{
			UObject* Object = Objects.GetByIndex(I);
			if (!Object || Object->Class != Wanted || !IsLiveObject(Object))
				continue;
			if (Object->GetName().rfind("Default__", 0) == 0)
				continue;
			if (!First)
				First = Object;
			UUserWidget* Widget = static_cast<UUserWidget*>(Object);
			if (Widget->IsVisible())
				return Object;
		}
		return First;
	}

	UObject* FindLiveByClass(const char* ClassName)
	{
		// Resolve the class once and compare class pointers, so the scan does
		// not build a name string for every object.
		UClass* Wanted = FindClassByName(ClassName);   // cached; see FindVisibleLiveByClass
		if (!Wanted)
			return nullptr;

		auto& Objects = UObject::GetGlobalObjects();
		for (int32_t I = 0; I < Objects.Count(); ++I)
		{
			UObject* Object = Objects.GetByIndex(I);
			if (!Object || Object->Class != Wanted || !IsLiveObject(Object))
				continue;
			if (Object->GetName().rfind("Default__", 0) == 0)
				continue;
			return Object;
		}
		return nullptr;
	}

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

	UWidgetLayoutLibrary* LayoutLib()
	{
		static UWidgetLayoutLibrary* Lib = nullptr;
		if (!Lib)
			Lib = UObject::FindObject<UWidgetLayoutLibrary>();
		return Lib;
	}

	USlateBlueprintLibrary* SlateLib()
	{
		static USlateBlueprintLibrary* Lib = nullptr;
		if (!Lib)
			Lib = UObject::FindObject<USlateBlueprintLibrary>();
		return Lib;
	}

	// The game's own input helpers. They read a Slate input event without any
	// knowledge of its layout, so the page never interprets event bytes.
	UKismetInputLibrary* InputLib()
	{
		static UKismetInputLibrary* Lib = nullptr;
		if (!Lib)
			Lib = UObject::FindObject<UKismetInputLibrary>();
		return Lib;
	}

	// Wide storage for FText inputs. Conv_StringToText copies, but keeping the
	// source alive until the next rebuild matches the rest of the mod's caution
	// around FString borrowing.
	std::deque<std::wstring> g_TextStorage;

	FText MakeText(const std::string& Utf8)
	{
		if (!TextLib())
			return FText();
		std::wstring Wide;
		if (!Utf8.empty())
		{
			int Len = MultiByteToWideChar(CP_UTF8, 0, Utf8.c_str(), -1, nullptr, 0);
			if (Len > 1)
			{
				Wide.resize(Len - 1);
				MultiByteToWideChar(CP_UTF8, 0, Utf8.c_str(), -1, Wide.data(), Len);
			}
		}
		g_TextStorage.push_back(Wide);
		return TextLib()->Conv_StringToText(FString(g_TextStorage.back().c_str()));
	}

	FText MakeText(const wchar_t* Text)
	{
		if (!TextLib())
			return FText();
		return TextLib()->Conv_StringToText(FString(Text));
	}

	bool FunctionsReady()
	{
		static bool Ready = false;
		if (Ready)
			return true;
		const char* Names[] = {
			"Function Sheik.SheikTabBase.SetLabel",
			"Function Sheik.SheikTabBase.SelectTab",
			"Function WBP_Sheik_Button.WBP_Sheik_Button_C.SetLabel",
			"Function WBP_Sheik_MultiToggle.WBP_Sheik_MultiToggle_C.AddOption",
			"Function WBP_Sheik_MultiToggle.WBP_Sheik_MultiToggle_C.RemoveAllOptions",
			"Function WBP_Sheik_MultiToggle.WBP_Sheik_MultiToggle_C.SetCurrentOptionByIndex",
			"Function WBP_Sheik_MultiToggle.WBP_Sheik_MultiToggle_C.ForceCurrentOptionUpdate",
			"Function UMG.Widget.SetVisibility",
			"Function UMG.Widget.GetCachedGeometry",
			"Function UMG.WidgetLayoutLibrary.GetMousePositionOnPlatform",
			"Function UMG.SlateBlueprintLibrary.IsUnderLocation",
			"Function Engine.KismetSystemLibrary.ExecuteConsoleCommand",
			"Function Engine.KismetTextLibrary.Conv_StringToText",
		};
		for (const char* Name : Names)
			if (!UObject::FindObject<UFunction>(Name))
			{
				RVLog::Line("RVTAB", std::string("missing function ") + Name);
				return false;
			}
		Ready = true;
		return true;
	}

	bool IsMouseDown()
	{
		return (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
	}

	// The fallback mouse and pad reads only act while this process owns the
	// foreground window. Keys and pad keys arrive as the game's own events
	// and need no check.
	bool GameInForeground()
	{
		const HWND Window = GetForegroundWindow();
		DWORD Process = 0;
		if (!Window)
			return false;
		GetWindowThreadProcessId(Window, &Process);
		return Process == GetCurrentProcessId();
	}

	bool IsUnder(UWidget* Widget)
	{
		if (!Widget || !LayoutLib() || !SlateLib())
			return false;
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!World)
			return false;
		const FGeometry Geometry = Widget->GetCachedGeometry();
		// IsUnderLocation takes an absolute coordinate. Try the viewport
		// position first, then the raw platform position; windowed/DXVK
		// setups can expose only one of them in the space Slate uses.
		FVector2D Mouse = LayoutLib()->GetMousePositionOnViewport(World);
		if (SlateLib()->IsUnderLocation(Geometry, Mouse))
			return true;
		FVector2D Platform = LayoutLib()->GetMousePositionOnPlatform();
		return SlateLib()->IsUnderLocation(Geometry, Platform);
	}

	// Classes by short name. This used to copy the whole object array and build a name for every
	// object on each call - tens of milliseconds - and it is asked from the ProcessEvent hook. A class
	// is found once (a cheap IsA before any name is built) and reused while it is still a live object;
	// a class that is not loaded yet is looked for again at most once a second.
	UClass* FindClassByName(const char* Name)
	{
		static std::unordered_map<std::string, UClass*> s_Found;
		static std::unordered_map<std::string, ULONGLONG> s_RetryAt;
		const std::string Key(Name);
		auto It = s_Found.find(Key);
		if (It != s_Found.end())
		{
			// Live AND still that class: a reloaded blueprint can put a different class at the
			// address the old one was freed from.
			if (It->second && IsLiveObject(It->second) && It->second->GetName() == Key)
				return It->second;
			s_Found.erase(It);
		}
		const ULONGLONG Now = GetTickCount64();
		auto Retry = s_RetryAt.find(Key);
		if (Retry != s_RetryAt.end() && Now < Retry->second)
			return nullptr;
		UClass* ClassClass = UClass::StaticClass();
		auto& Objects = UObject::GetGlobalObjects();
		for (int32_t I = 0; I < Objects.Count(); ++I)
		{
			UObject* Obj = Objects.GetByIndex(I);
			if (!Obj || !Obj->IsA(ClassClass) || Obj->GetName() != Key)
				continue;
			s_Found[Key] = static_cast<UClass*>(Obj);
			s_RetryAt.erase(Key);
			return static_cast<UClass*>(Obj);
		}
		s_RetryAt[Key] = Now + 1000;
		return nullptr;
	}

	bool IsClassChildOf(UClass* Class, UClass* Base)
	{
		for (UClass* C = Class; C; C = static_cast<UClass*>(C->SuperField))
			if (C == Base)
				return true;
		return false;
	}

	// The SDK places UFunction's own fields 0x10 too early. UStruct is 0xB0
	// bytes on this engine, so NumParms is at 0xB4 and ParmsSize at 0xB6. The
	// SDK fields read zero for every function.
	uint8_t FunctionNumParms(UFunction* Fn)
	{
		return Fn ? *reinterpret_cast<uint8_t*>(reinterpret_cast<char*>(Fn) + 0xB4) : 0;
	}

	uint16_t FunctionParmsSize(UFunction* Fn)
	{
		return Fn ? *reinterpret_cast<uint16_t*>(reinterpret_cast<char*>(Fn) + 0xB6) : 0;
	}

	// A function's parameters, read from its FProperty chain. UE 4.25+ layout:
	// FField has the field class at +0x08, Next at +0x20 and the name at
	// +0x28; FProperty has ElementSize at +0x3C, flags at +0x40 and the offset
	// at +0x4C; an object property's class is at +0x78. The field class
	// starts with its FName.
	struct FnParam
	{
		std::string Name;
		std::string Type;
		int Offset = 0;
		int Size = 0;
		UClass* ObjectClass = nullptr;
	};

	struct RawParam
	{
		FName Name;
		FName Type;
		int32_t Offset;
		int32_t Size;
		uint64_t Flags;
		void* ObjectClass;
	};

	int ReadRawParamsLeaf(UFunction* Fn, RawParam* Out, int Cap)
	{
		__try
		{
			int Count = 0;
			uint8_t* F = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(Fn) + 0x50);
			for (int Guard = 0; F && Guard < 64 && Count < Cap; ++Guard,
				F = *reinterpret_cast<uint8_t**>(F + 0x20))
			{
				RawParam& P = Out[Count];
				uint8_t* FieldClass = *reinterpret_cast<uint8_t**>(F + 0x08);
				P.Name = *reinterpret_cast<FName*>(F + 0x28);
				P.Type = FieldClass ? *reinterpret_cast<FName*>(FieldClass) : FName();
				P.Size = *reinterpret_cast<int32_t*>(F + 0x3C);
				P.Flags = *reinterpret_cast<uint64_t*>(F + 0x40);
				P.Offset = *reinterpret_cast<int32_t*>(F + 0x4C);
				P.ObjectClass = *reinterpret_cast<void**>(F + 0x78);
				if (P.Flags & 0x80) // CPF_Parm
					++Count;
			}
			return Count;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return -1;
		}
	}

	std::vector<FnParam> ReadFunctionParams(UFunction* Fn)
	{
		std::vector<FnParam> Out;
		if (!Fn)
			return Out;
		RawParam Raw[16] = {};
		const int Count = ReadRawParamsLeaf(Fn, Raw, 16);
		for (int I = 0; I < Count; ++I)
		{
			FnParam P;
			P.Name = Raw[I].Name.GetName();
			P.Type = Raw[I].Type.GetName();
			P.Offset = Raw[I].Offset;
			P.Size = Raw[I].Size;
			if (P.Type == "ObjectProperty" && IsLiveObject(static_cast<UObject*>(Raw[I].ObjectClass)) &&
				static_cast<UObject*>(Raw[I].ObjectClass)->IsA(UClass::StaticClass()))
				P.ObjectClass = static_cast<UClass*>(Raw[I].ObjectClass);
			Out.push_back(P);
		}
		return Out;
	}

	std::string DescribeParams(const std::vector<FnParam>& Params)
	{
		std::string S;
		for (const FnParam& P : Params)
			S += P.Name + ":" + P.Type + (P.ObjectClass ? "(" + P.ObjectClass->GetName() + ")" : "") +
				"@" + std::to_string(P.Offset) + "/" + std::to_string(P.Size) + " ";
		return S.empty() ? std::string("none") : S;
	}

	// A function's parameter offset by name, cached per function. A Blueprint
	// key event carries an FKeyEvent by value, so its offset is all the page
	// needs from the function description.
	int ParamOffset(UFunction* Function, const char* Name)
	{
		static std::vector<std::pair<UFunction*, int>> s_Cache;
		for (const auto& Entry : s_Cache)
			if (Entry.first == Function)
				return Entry.second;
		int Found = -1;
		for (const FnParam& P : ReadFunctionParams(Function))
			if (P.Name == Name)
			{
				Found = P.Offset;
				break;
			}
		s_Cache.emplace_back(Function, Found);
		return Found;
	}

	// The key and repeat flag of a native key event, through the game's own
	// KismetInputLibrary. The event comes from the parameter block the engine
	// passed to the Blueprint function.
	bool NativeKeyName(UFunction* Function, void* Parms, FName& Key, bool& Repeat)
	{
		UKismetInputLibrary* Lib = InputLib();
		const int Offset = ParamOffset(Function, "InKeyEvent");
		if (!Lib || Offset < 0 || !Parms)
			return false;
		const FKeyEvent& Event = *reinterpret_cast<const FKeyEvent*>(
			reinterpret_cast<char*>(Parms) + Offset);
		bool bRepeat = false;
		FName Name;
		__try
		{
			Name = Lib->GetKey(Event).KeyName;
			bRepeat = Lib->InputEvent_IsRepeat(Event);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
		Key = Name;
		Repeat = bRepeat;
		return true;
	}

	bool GuardedCall(UObject* Object, UFunction* Fn, void* Parms)
	{
		__try
		{
			Object->ProcessEvent(Fn, Parms);
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	// ---------------------------------------------------------------- UI state
	enum class Column { Toolbar, List, Modes, Action };

	struct Ui
	{
		FLive PersistentTabs;
		FLive Manager;
		FLive TabBox;
		FLive OurTab;
		FLive RootOverlay;
		FLive PersistentScreen;
		FLive ContentRoot;
		FLive NativeScreen;
		FLive HostScreen;
		FLive HostHud;
		std::string HostName;
		bool SeparateHost = false;   // our own widget, not the HUD's cached screen
		std::wstring HostGroupName;
		bool PendingShow = false;
		bool PendingHide = false;
		bool ReturnToPlay = false;   // close selected the Play tab; refocus its screen
		ULONGLONG PendingHideAt = 0;
		bool NativeInputActive = false;
		int OurTabIndex = -1;
		std::vector<FLive> HostNativeWidgets;
		std::vector<FLive> HostHidden;
		FLive TopBattlePass;
		std::vector<FLive> ChromeWidgets;
		FLive Page;
		UUserWidget* PageRaw = nullptr;
		UOverlaySlot* PageSlot = nullptr;

		// Server page widgets. The toolbar rows are native settings toggles,
		// the server and mode rows are the Social panel's player rows.
		FLive ShowRow;
		FLive ModeFilterRow;
		FLive SortRow;
		FLive CommunityRow;
		FLive List;
		FLive ModeList;
		FLive Panel;
		FLive ActionButton;
		FLive Footer;
		FLive Hints;
		FLive KeyHints;
		FLive QueueHint;
		std::string QueueHintSig;
		std::vector<FLive> ListRows;
		std::vector<FLive> ModeRows;
		std::vector<std::string> ListRowSig;
		std::vector<std::string> ModeRowSig;
		UClass* RowClass = nullptr;
		FLinearColor ToneColor[4] = {};
		bool HaveColors = false;
		std::string PanelSig, ActionSig, FooterSig, ToolbarSig;

		// Server page state.
		int ShowIndex = 0;
		int ModeIndex = 0;      // 0 = any mode, else KnownModes()[ModeIndex - 1]
		int SortIndex = 0;
		Column Focus = Column::List;
		int ToolbarFocus = 0;
		int ListFocus = 0;      // index into RowItems
		int ModeFocus = 0;
		std::string SelectedKey;
		std::string SelectedMode;
		std::vector<ServerBrowserModel::Entry> Entries;
		std::vector<ServerBrowserModel::ListItem> Items;
		std::vector<int> RowEntries; // entry index of each visible row
		int ScrolledList = -1;
		int ScrolledMode = -1;
		std::string ScrolledModesKey;
		ULONGLONG NextRender = 0;
		// The toolbar toggles are only told about a focus change once, so a
		// render never restarts a native focus animation.
		bool ToolbarFocusSet[4] = {};
		bool ToolbarFocusValue[4] = {};
		// The game delivers gamepad keys to the page; the XInput fallback is
		// then no longer needed for the buttons, or for the stick once the
		// game sends stick keys of its own.
		bool NativePadSeen = false;
		bool NativeStickSeen = false;
		// The keyboard focus is set again shortly after the page opens, in
		// case the screen transition moves it after the show path runs.
		ULONGLONG ReassertFocusAt = 0;

		bool TabCreated = false;
		bool TabCreateAttempted = false;
		bool PageBuilt = false;
		bool PageAttempted = false;
		bool Open = false;
		ULONGLONG NextLabelSet = 0;
		ULONGLONG NextChromeDump = 0;
		uint32_t AppliedVersion = 0;

		bool PendingJoin = false;
		std::string PendingJoinConfig;
		std::string PendingJoinLabel;
		std::string PendingJoinRegion;
		ULONGLONG PendingRegionUntil = 0;
		ULONGLONG PendingJoinEarliest = 0;
		ULONGLONG PendingRegionNextPoll = 0;
		unsigned long long PendingJoinSeq = 0;
		// The server the backend has confirmed for the next queue. It survives
		// leaving the page (and forming a party) until another server is picked.
		std::string SelectedServerKey;
		std::string SelectedServerConfig;
		ULONGLONG MatchTraceUntil = 0;
		ULONGLONG MatchCheckAt = 0;
		std::string MatchCheckConfig;
		std::string PlayPendingConfig;
		ULONGLONG PlayPendingUntil = 0;
		bool PlayPendingWaitLogged = false;
		bool MatchStartedSeen = false;
	};

	Ui g_Ui;
	std::wstring g_NativeGroupName;
	bool g_LastMouse = false;

	// XInput is read directly for the page. The game's own controller path
	// only reaches a screen whose input group is active, which this host
	// screen is not, so the page keeps its own D-pad map.
	struct RV_XINPUT_GAMEPAD
	{
		WORD wButtons;
		BYTE bLeftTrigger;
		BYTE bRightTrigger;
		SHORT sThumbLX;
		SHORT sThumbLY;
		SHORT sThumbRX;
		SHORT sThumbRY;
	};
	struct RV_XINPUT_STATE
	{
		DWORD dwPacketNumber;
		RV_XINPUT_GAMEPAD Gamepad;
	};
	typedef DWORD (WINAPI* RV_XInputGetStateFn)(DWORD, RV_XINPUT_STATE*);
	RV_XInputGetStateFn g_XInputGetState = nullptr;
	bool g_XInputTried = false;
	WORD g_LastPadButtons = 0;

	RV_XInputGetStateFn GetXInput()
	{
		if (!g_XInputTried)
		{
			g_XInputTried = true;
			HMODULE Lib = LoadLibraryA("xinput1_4.dll");
			if (!Lib)
				Lib = LoadLibraryA("xinput1_3.dll");
			if (Lib)
				g_XInputGetState = reinterpret_cast<RV_XInputGetStateFn>(
					reinterpret_cast<void*>(GetProcAddress(Lib, "XInputGetState")));
			RVLog::Line("RVTAB", std::string("xinput ") +
				(g_XInputGetState ? "loaded" : "not found"));
		}
		return g_XInputGetState;
	}

	UWBP_Sheik_MultiToggle_C* MakeRow(UPanelWidget* Parent, const wchar_t* Label, int Y,
		EHorizontalAlignment Align = EHorizontalAlignment::HAlign_Fill,
		int Left = 90, int Right = 90)
	{
		if (!Parent || !WidgetLib())
			return nullptr;
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		APlayerController* PC = (GS && World) ? GS->GetPlayerController(World, 0) : nullptr;
		UClass* Class = UWBP_Sheik_MultiToggle_C::StaticClass();
		if (!World || !Class)
			return nullptr;
		UUserWidget* Created = WidgetLib()->Create(World, Class, PC);
		if (!Created)
			return nullptr;
		UWBP_Sheik_MultiToggle_C* Row = static_cast<UWBP_Sheik_MultiToggle_C*>(Created);
		if (Row->LabelTextBlock)
			Row->LabelTextBlock->SetText(MakeText(Label));
		Row->SetVisibility(ESlateVisibility::Visible);
		UOverlaySlot* Slot = static_cast<UOverlay*>(Parent)->AddChildToOverlay(Row);
		if (Slot)
		{
			Slot->SetHorizontalAlignment(Align);
			Slot->SetVerticalAlignment(EVerticalAlignment::VAlign_Top);
			FMargin Margin{};
			Margin.Left = (float)Left;
			Margin.Top = (float)Y;
			Margin.Right = (float)Right;
			Margin.Bottom = 0.0f;
			Slot->SetPadding(Margin);
		}
		return Row;
	}

	UWBP_Sheik_Button_C* MakeButton(UPanelWidget* Parent, const std::string& Label, int Y,
		EHorizontalAlignment Align = EHorizontalAlignment::HAlign_Fill,
		int Left = 90, int Right = 90)
	{
		if (!Parent || !WidgetLib())
			return nullptr;
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		APlayerController* PC = (GS && World) ? GS->GetPlayerController(World, 0) : nullptr;
		UClass* Class = UWBP_Sheik_Button_C::StaticClass();
		if (!World || !Class)
			return nullptr;
		UUserWidget* Created = WidgetLib()->Create(World, Class, PC);
		if (!Created)
			return nullptr;
		UWBP_Sheik_Button_C* Button = static_cast<UWBP_Sheik_Button_C*>(Created);
		Button->SetLabel(MakeText(Label));
		Button->SetVisibility(ESlateVisibility::Visible);
		UOverlaySlot* Slot = static_cast<UOverlay*>(Parent)->AddChildToOverlay(Button);
		if (Slot)
		{
			Slot->SetHorizontalAlignment(Align);
			Slot->SetVerticalAlignment(EVerticalAlignment::VAlign_Top);
			FMargin Margin{};
			Margin.Left = (float)Left;
			Margin.Top = (float)Y;
			Margin.Right = (float)Right;
			Margin.Bottom = 0.0f;
			Slot->SetPadding(Margin);
		}
		return Button;
	}

	// The native value slot between the arrows is sized for short numbers and
	// scales longer words down to fit. Put the value in the large row label
	// instead, and hide the native value.
	void SetToolbarLabelValue(UWBP_Sheik_MultiToggle_C* Row, const char* Label, const std::string& Value)
	{
		if (!Row)
			return;
		if (Row->CurrentOptionTextBlock)
			Row->CurrentOptionTextBlock->SetVisibility(ESlateVisibility::Collapsed);
		if (Row->LabelTextBlock)
			Row->LabelTextBlock->SetText(MakeText(std::string(Label) + ": " + Value));
		RVLog::Line("RVTAB", std::string("toolbar label ") + Label + " = " + Value);
	}

	// A widget created at runtime is not part of the screen's input group just
	// because it is parented. Mark it navigable and announce it to the screen
	// input path the same way the native widgets are announced in Construct.
	void SetRowOptions(UWBP_Sheik_MultiToggle_C* Row, const std::vector<FText>& Options, int Selected)	{
		if (!Row)
			return;
		Row->RemoveAllOptions(true);
		for (const FText& Option : Options)
			Row->AddOption(Option, false);
		if (Selected >= 0 && Selected < (int)Options.size())
			Row->SetCurrentOptionByIndex(Selected, false);
		Row->ForceCurrentOptionUpdate(false);
	}

		std::string SizeText(UWidget* W)
		{
			if (!W || !SlateLib())
				return "?";
			FVector2D Size = SlateLib()->GetLocalSize(W->GetCachedGeometry());
			return std::to_string((int)Size.X) + "x" + std::to_string((int)Size.Y);
		}

		std::string WidgetText(UWidget* W)
		{
			if (!W)
				return "null";
			const char* Vis = W->IsVisible() ? "v" : "h";
			std::string Pos = "?";
			if (SlateLib())
			{
				FVector2D Local{};
				FVector2D Abs = SlateLib()->LocalToAbsolute(W->GetCachedGeometry(), Local);
				Pos = std::to_string((int)Abs.X) + "," + std::to_string((int)Abs.Y);
			}
			return (W->GetName().empty() ? std::string("?") : W->GetName()) + "(" +
				(W->Class ? W->Class->GetName() : "?") + "," + Vis + "," + Pos + "," +
				SizeText(W) + ")";
		}

		void DumpTree(UWidget* W, int Depth, int& Count)
		{
			if (!W || Count >= 200 || Depth > 8)
				return;
			++Count;
			RVLog::Line("RVTREE", std::string(Depth * 2, ' ') + WidgetText(W));
			if (W->IsA(UPanelWidget::StaticClass()))
			{
				TArray<UWidget*> Kids = static_cast<UPanelWidget*>(W)->GetAllChildren();
				for (int32_t I = 0; I < Kids.Count(); ++I)
					DumpTree(Kids[I], Depth + 1, Count);
			}
			else if (W->IsA(UUserWidget::StaticClass()))
			{
				UUserWidget* UW = static_cast<UUserWidget*>(W);
				if (UW->WidgetTree && UW->WidgetTree->RootWidget)
					DumpTree(UW->WidgetTree->RootWidget, Depth + 1, Count);
			}
		}

		// One line per open that shows why the top bar is or is not on screen:
		// the chrome widgets the persistent screen owns, the tab box, and every
		// child of the frontend root overlay in draw order.
		void DumpChromeState(const char* Why)
		{
			std::string Chrome;
			for (FLive& L : g_Ui.ChromeWidgets)
				Chrome += WidgetText(L.GetAs<UWidget>()) + " ";
			RVLog::Line("RVTAB", std::string("chrome[") + Why + "] count=" +
				std::to_string(g_Ui.ChromeWidgets.size()) + " " + Chrome);

			UWidget* Tabs = g_Ui.PersistentTabs.GetAs<UWidget>();
			UWidget* Box = g_Ui.TabBox.GetAs<UWidget>();
			RVLog::Line("RVTAB", std::string("chrome[") + Why + "] tabs=" +
				WidgetText(Tabs) + " box=" + WidgetText(Box) + " children=" +
				std::to_string(Box ? static_cast<UHorizontalBox*>(Box)->GetAllChildren().Count() : -1));
			if (UHorizontalBox* HBox = static_cast<UHorizontalBox*>(Box))
			{
				TArray<UWidget*> Kids = HBox->GetAllChildren();
				for (int32_t I = 0; I < Kids.Count(); ++I)
					RVLog::Line("RVTAB", std::string("chrome[") + Why + "] tab[" +
						std::to_string(I) + "] " + WidgetText(Kids[I]) + " label=" +
						TabVisibleLabel(Kids[I]));
			}

			RVLog::Line("RVTAB", std::string("chrome[") + Why + "] page=" +
				WidgetText(g_Ui.PageRaw) + " slotpad=" +
				(g_Ui.PageSlot ? std::to_string((int)g_Ui.PageSlot->Padding.Top) : std::string("?")));
			if (UOverlay* Root = g_Ui.RootOverlay.GetAs<UOverlay>())
			{
				TArray<UWidget*> Kids = Root->GetAllChildren();
				for (int32_t I = 0; I < Kids.Count() && I < 24; ++I)
					RVLog::Line("RVTAB", std::string("chrome[") + Why + "] root[" +
						std::to_string(I) + "] " + WidgetText(Kids[I]));
			}
			else
				RVLog::Line("RVTAB", std::string("chrome[") + Why + "] root overlay dead");
		}

	void SetPageVisible(bool Visible)
	{
		// The page lives on its own host screen, which Tick shows and hides
		// with the tab. This records whether our tab is the active one.
		g_Ui.Open = Visible;
		g_PageOpenFlag.store(Visible);
		// The persistent top nav draws the Battle Pass progress widget for
		// every tab. Hide it on our page and restore it when the tab is left.
		if (UWidget* TopBp = g_Ui.TopBattlePass.GetAs<UWidget>())
			TopBp->SetVisibility(Visible ? ESlateVisibility::Collapsed
				: ESlateVisibility::Visible);
	}

	bool OurTabSelected()
	{
		// USheikTabBase stores the selected flag at 0x0448 and the persistent
		// tab Blueprint sets it from the native manager. Read the field
		// directly: the Blueprint GetIsSelected return path is not reliable on
		// this class and a bad value would gate all input off.
		if (USheikTabBase* Tab = g_Ui.OurTab.GetAs<USheikTabBase>())
			return Tab->bIsSelected;
		return false;
	}

	void SetOurTabSelected(bool Selected)
	{
		UUserWidget* Tab = g_Ui.OurTab.GetAs<UUserWidget>();
		if (!Tab)
			return;
		UFunction* Fn = UObject::FindObject<UFunction>(
			"Function WBP_Sheik_Tab_Persistent.WBP_Sheik_Tab_Persistent_C.SelectTab");
		if (!Fn)
			return;
		struct { bool IsSelected; bool SkipAnimation; } Params{ Selected, false };
		Tab->ProcessEvent(Fn, &Params);
		RVLog::Line("RVTAB", std::string("tab SelectTab ") + (Selected ? "true" : "false"));
	}


	void ApplyState(const Snapshot& S);
	bool StartNativeMatchmaking(const std::string& Config);
	bool StartMatchmakingWithConfig(const std::string& Config);

	bool SelectPlayTab();

	void ClosePage()
	{
		if (!g_Ui.Open)
			return;
		SetPageVisible(false);
		// Select Play through the tab manager, which also switches the native
		// screen back to the landing page. The hide path uses this to give the
		// landing page its input group back; a plain tab switch away from the
		// page must leave the new tab's own focus alone.
		g_Ui.ReturnToPlay = true;
		USheikFrontendPersistentScreen* P = g_Ui.PersistentScreen.GetAs<USheikFrontendPersistentScreen>();
		if (P)
		{
			P->EnableTabInput(true, true);
			RVLog::Line("RVTAB", std::string("tab input enabled on close, enabled=") +
				(P->IsTabInputEnabled() ? "1" : "0"));
		}
		const bool Selected = SelectPlayTab();
		if (!Selected && P)
			P->NavigateToTabIndex(0);
		// Hide on the next tick instead of waiting for the selection poll.
		g_Ui.PendingHideAt = GetTickCount64() + 100;
		RVLog::Line("RVTAB", std::string("page closed via native Play tab, SetSelectedTab=") +
			(Selected ? "1" : "0"));
	}

	// Drops every cached frontend pointer after a map transition. The old
	// world's widgets are gone, but the flags would otherwise keep Tick from
	// rebuilding the tab on the new frontend.
	void ResetUiState()
	{
		const int ShowIndex = g_Ui.ShowIndex, ModeIndex = g_Ui.ModeIndex, SortIndex = g_Ui.SortIndex;
		const std::string SelectedKey = g_Ui.SelectedKey, SelectedMode = g_Ui.SelectedMode;
		g_Ui = Ui{};
		// The player's view choices survive a map change.
		g_Ui.ShowIndex = ShowIndex;
		g_Ui.ModeIndex = ModeIndex;
		g_Ui.SortIndex = SortIndex;
		g_Ui.SelectedKey = SelectedKey;
		g_Ui.SelectedMode = SelectedMode;
		g_PageOpenFlag.store(false);
	}

	// Reorders the tab box slots so the last child (our new tab) sits at index 1.
	// Moving the existing slots keeps every tab's original padding and sizing.
	std::string TabVisibleLabel(UWidget* Tab)
	{
		if (!Tab)
			return "?";
		UUserWidget* Widget = static_cast<UUserWidget*>(Tab);
		if (!Widget->WidgetTree || !Widget->WidgetTree->RootWidget)
			return "?";
		UWidget* Label = FindDescendantByName(Widget->WidgetTree->RootWidget, "Label");
		if (!Label || !Label->IsA(UTextBlock::StaticClass()))
			Label = FindFirstTextBlock(Widget->WidgetTree->RootWidget);
		if (Label && Label->IsA(UTextBlock::StaticClass()))
			return TextToString(static_cast<UTextBlock*>(Label)->Text);
		return "?";
	}

	int32_t FindSlotsOffset(UHorizontalBox* Box)
	{
		if (!Box)
			return -1;
		TArray<UWidget*> Kids = Box->GetAllChildren();
		const int32_t Want = Kids.Count();
		for (int32_t Off = 0xE0; Off <= 0x140; Off += 8)
		{
			auto* Slots = reinterpret_cast<TArray<UPanelSlot*>*>((char*)Box + Off);
			const int32_t Count = Slots->Count();
			if (Count != Want || Count <= 0 || Count > 64)
				continue;
			UPanelSlot** Data = Slots->Data();
			if (!Data)
				continue;
			bool Ok = true;
			for (int32_t I = 0; I < Count; ++I)
			{
				UPanelSlot* S = Data[I];
				if (!S || !IsLiveObject(S) || S->Parent != Box)
				{
					Ok = false;
					break;
				}
			}
			if (Ok)
				return Off;
		}
		return -1;
	}

	void MoveTabToSlot1(UHorizontalBox* Box, UWidget* Ours)
	{
		if (!Box || !Ours)
			return;

		// The tab bar's slots carry the layout that makes the tabs look right.
		// Removing and re-adding children creates fresh slots, so save the four
		// layout fields per child and apply them to the rebuilt slots.
		struct FSavedSlot
		{
			UWidget* Content;
			FMargin Padding;
			FSlateChildSize Size;
			EHorizontalAlignment HAlign;
			EVerticalAlignment VAlign;
		};
		std::vector<FSavedSlot> Saved;
		const int32_t SlotsOff = FindSlotsOffset(Box);
		if (SlotsOff >= 0)
		{
			auto* Slots = reinterpret_cast<TArray<UPanelSlot*>*>((char*)Box + SlotsOff);
			for (int32_t I = 0; I < Slots->Count(); ++I)
			{
				UPanelSlot* S = (*Slots)[I];
				if (!S || !S->Content || !IsLiveObject(S))
					continue;
				auto* HS = static_cast<UHorizontalBoxSlot*>(S);
				Saved.push_back({ S->Content, HS->Padding, HS->Size,
					HS->HorizontalAlignment, HS->VerticalAlignment });
			}
		}
		RVLog::Line("RVTAB", "tab box before: " + WidgetText(Box) + " saved slots=" +
			std::to_string(Saved.size()));

		TArray<UWidget*> Children = Box->GetAllChildren();
		std::vector<UWidget*> Order;
		for (int32_t I = 0; I < Children.Count(); ++I)
			if (Children[I] && Children[I] != Ours)
				Order.push_back(Children[I]);

		while (Box->GetAllChildren().Count() > 0)
			if (!Box->RemoveChildAt(0))
				break;

		if (Order.empty())
		{
			Box->AddChildToHorizontalBox(Ours);
		}
		else
		{
			Box->AddChildToHorizontalBox(Order[0]);
			Box->AddChildToHorizontalBox(Ours);
			for (size_t I = 1; I < Order.size(); ++I)
				Box->AddChildToHorizontalBox(Order[I]);
		}

		// Reapply the saved slot layout by content pointer.
		const int32_t NewOff = FindSlotsOffset(Box);
		if (NewOff >= 0)
		{
			auto* Slots = reinterpret_cast<TArray<UPanelSlot*>*>((char*)Box + NewOff);
			for (int32_t I = 0; I < Slots->Count(); ++I)
			{
				UPanelSlot* S = (*Slots)[I];
				if (!S || !S->Content)
					continue;
				for (const FSavedSlot& SavedSlot : Saved)
					if (SavedSlot.Content == S->Content)
					{
						auto* HS = static_cast<UHorizontalBoxSlot*>(S);
						HS->SetPadding(SavedSlot.Padding);
						HS->SetSize(SavedSlot.Size);
						HS->SetHorizontalAlignment(SavedSlot.HAlign);
						HS->SetVerticalAlignment(SavedSlot.VAlign);
						break;
					}
			}
		}

		Box->ForceLayoutPrepass();
		Box->InvalidateLayoutAndVolatility();
		RVLog::Line("RVTAB", "tab box rebuilt with our tab at index 1: " + WidgetText(Box));
		TArray<UWidget*> After = Box->GetAllChildren();
		for (int32_t I = 0; I < After.Count(); ++I)
			RVLog::Line("RVTAB", "tab box child[" + std::to_string(I) + "] " +
				WidgetText(After[I]) + " label=" + TabVisibleLabel(After[I]));
	}


	void SetTabLabel(UUserWidget* Tab, const FText& Text)
	{
		if (!Tab || !Tab->WidgetTree || !Tab->WidgetTree->RootWidget)
			return;
		UWidget* Label = FindDescendantByName(Tab->WidgetTree->RootWidget, "Label");
		if (!Label || !Label->IsA(UTextBlock::StaticClass()))
			Label = FindFirstTextBlock(Tab->WidgetTree->RootWidget);
		if (!Label || !Label->IsA(UTextBlock::StaticClass()))
			return;
		UTextBlock* Block = static_cast<UTextBlock*>(Label);
		Block->SetText(Text);
		if (UFunction* SetLabelFn = UObject::FindObject<UFunction>(
			"Function WBP_Sheik_Tab_Persistent.WBP_Sheik_Tab_Persistent_C.SetLabel"))
		{
			struct { FText InLabel; } Params{};
			Params.InLabel = Text;
			Tab->ProcessEvent(SetLabelFn, &Params);
		}
		if (UKismetSystemLibrary* KSL = UObject::FindObject<UKismetSystemLibrary>())
			if (UObject::FindObject<UFunction>(
				"Function Engine.KismetSystemLibrary.SetTextPropertyByName"))
				KSL->SetTextPropertyByName(Tab, FName("SavedLabelTxt"), Text);
		static bool Logged = false;
		if (!Logged)
		{
			Logged = true;
			RVLog::Line("RVTAB", "tab label block " + Block->GetName() + " set");
		}
	}


	UFunction* g_DisplayTabByIndex = nullptr;
	UFunction* g_OnTabSelected = nullptr;
	UFunction* g_OnTabSelectedCb = nullptr;
	UFunction* g_SetSelectedTab = nullptr;
	UFunction* g_GetSelectedTabIndex = nullptr;
	UFunction* g_GetSelectedTab = nullptr;
	UFunction* g_PlaySelected = nullptr;
	// The object a lobby Play press passes to PlaySelected, kept so the
	// tab's press can pass the same one.
	FLive LastPlaySelectedArg;

	// Selects the Play tab the way a click does: the tab manager's own
	// SetSelectedTab with the Play tab widget. NavigateToTabIndex on the
	// persistent screen does not move the tab bar's selection.
	bool SelectPlayTab()
	{
		UObject* Manager = g_Ui.Manager.Get();
		UHorizontalBox* Box = g_Ui.TabBox.GetAs<UHorizontalBox>();
		if (!Manager || !Box || !g_SetSelectedTab)
			return false;
		TArray<UWidget*> Kids = Box->GetAllChildren();
		if (Kids.Count() == 0 || !Kids[0])
			return false;
		const std::vector<FnParam> Params = ReadFunctionParams(g_SetSelectedTab);
		const int Size = FunctionParmsSize(g_SetSelectedTab);
		RVLog::Line("RVTAB", "SetSelectedTab params: " + DescribeParams(Params) +
			"size=" + std::to_string(Size));
		if (Size <= 0 || Size > 0x400)
			return false;
		std::vector<unsigned char> Buf((size_t)Size + 16, 0);
		bool Filled = false;
		for (const FnParam& P : Params)
		{
			if (P.Type == "ObjectProperty" && P.Offset + 8 <= Size && !Filled &&
				(!P.ObjectClass || Kids[0]->IsA(P.ObjectClass)))
			{
				*reinterpret_cast<UObject**>(Buf.data() + P.Offset) = Kids[0];
				Filled = true;
			}
			else if (P.Type == "IntProperty" && P.Offset + 4 <= Size)
			{
				*reinterpret_cast<int32_t*>(Buf.data() + P.Offset) = 0;
				Filled = true;
			}
		}
		if (!Filled)
			return false;
		return GuardedCall(Manager, g_SetSelectedTab, Buf.data());
	}

	AIGUI_HUDBase* FindFrontendHud(APlayerController* PC)
	{
		if (!PC)
			return nullptr;
		AHUD* H = PC->GetHUD();
		if (H && H->IsA(AIGUI_HUDBase::StaticClass()))
			return static_cast<AIGUI_HUDBase*>(H);
		return nullptr;
	}

	// GetScreenInstance is a reflected call with a hidden soft-class slot.
	// Keep the SEH in a function with no C++ objects of its own.
	UIGUI_ScreenBase* GetHudScreenSafe(AIGUI_HUDBase* Hud)
	{
		__try
		{
			return Hud ? Hud->GetScreenInstance() : nullptr;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return nullptr;
		}
	}

	bool MakeSoftClass(UClass* Class, unsigned char Out[0x28])
	{
		UKismetSystemLibrary* KSL = UObject::FindObject<UKismetSystemLibrary>();
		UFunction* Fn = UObject::FindObject<UFunction>(
			"Function Engine.KismetSystemLibrary.Conv_ClassToSoftClassReference");
		if (!KSL || !Fn || !Class)
			return false;
		unsigned char Buf[0x30] = {};
		*reinterpret_cast<UClass**>(Buf) = Class;
		KSL->ProcessEvent(Fn, Buf);
		memcpy(Out, Buf + 0x8, 0x28);
		return true;
	}

	// A soft pointer is a weak pointer (8 bytes), a tag (4 bytes and 4 of
	// padding), then the FSoftObjectPath at +0x10. The engine makes the path's
	// FName: the SDK FName constructor only finds names that already exist, and
	// the path of a class that is not loaded yet is often not in the table.
	bool MakeSoftPtr(const wchar_t* ObjectPath, unsigned char Out[0x28])
	{
		UKismetSystemLibrary* KSL = UObject::FindObject<UKismetSystemLibrary>();
		UFunction* MakeFn = UObject::FindObject<UFunction>(
			"Function Engine.KismetSystemLibrary.MakeSoftObjectPath");
		if (!KSL || !MakeFn || !ObjectPath)
			return false;
		UKismetSystemLibrary_MakeSoftObjectPath_Params P{};
		P.PathString = FString(ObjectPath);
		if (!GuardedCall(KSL, MakeFn, &P) || P.ReturnValue.AssetPathName.ComparisonIndex == 0)
			return false;
		memset(Out, 0, 0x28);
		*reinterpret_cast<int32_t*>(Out) = -1;
		memcpy(Out + 0x10, &P.ReturnValue, sizeof(FSoftObjectPath));
		return true;
	}

	UClass* LoadClassByPathRaw(const wchar_t* ObjectPath)
	{
		UKismetSystemLibrary* KSL = UObject::FindObject<UKismetSystemLibrary>();
		UFunction* LoadFn = UObject::FindObject<UFunction>(
			"Function Engine.KismetSystemLibrary.LoadClassAsset_Blocking");
		if (!KSL || !LoadFn)
			return nullptr;
		unsigned char Buf[0x30] = {};
		if (!MakeSoftPtr(ObjectPath, Buf) || !GuardedCall(KSL, LoadFn, Buf))
			return nullptr;
		return *reinterpret_cast<UClass**>(Buf + 0x28);
	}

	UClass* LoadClassByPath(const wchar_t* ObjectPath)
	{
		UClass* Loaded = LoadClassByPathRaw(ObjectPath);
		RVLog::Line("RVTAB", std::string("loaded class ") +
			(Loaded ? Loaded->GetName() : "null"));
		return Loaded;
	}

	UClass* LoadClassByAssetRaw(const wchar_t* AssetPath)
	{
		UKismetSystemLibrary* KSL = UObject::FindObject<UKismetSystemLibrary>();
		UFunction* LoadFn = UObject::FindObject<UFunction>(
			"Function Engine.KismetSystemLibrary.LoadAsset_Blocking");
		if (!KSL || !LoadFn)
			return nullptr;
		unsigned char Buf[0x30] = {};
		if (!MakeSoftPtr(AssetPath, Buf) || !GuardedCall(KSL, LoadFn, Buf))
			return nullptr;
		UObject* Asset = *reinterpret_cast<UObject**>(Buf + 0x28);
		if (Asset && Asset->IsA(UClass::StaticClass()))
			return static_cast<UClass*>(Asset);
		if (Asset && Asset->IsA(UBlueprint::StaticClass()))
			return *reinterpret_cast<UClass**>(reinterpret_cast<char*>(Asset) + 0x30);
		return nullptr;
	}

	UClass* LoadClassByAsset(const wchar_t* AssetPath)
	{
		UClass* Loaded = LoadClassByAssetRaw(AssetPath);
		RVLog::Line("RVTAB", std::string("loaded asset class ") +
			(Loaded ? Loaded->GetName() : "null"));
		return Loaded;
	}

	// GetOrCreateScreenInstance is a first-class HUD call: it creates the
	// screen, parents it into the frontend sorting layer, and registers it in
	// both HUD maps under the UClass name. A manually created widget is not a
	// real screen.
	// A separate instance of the host class, not the HUD's cached one, so the
	// game's own restricted-match screen stays free. The widget is added to the
	// viewport because the HUD's navigation would create or return its cached
	// instance instead. The page sets its own input group and focus.
	UIGUI_ScreenBase* CreateStandaloneHostScreen(UClass* Class, APlayerController* PC)
	{
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		UWidgetBlueprintLibrary* Lib = WidgetLib();
		if (!Class || !PC || !World || !Lib)
			return nullptr;
		UUserWidget* Created = Lib->Create(World, Class, PC);
		if (!Created)
			return nullptr;
		Created->AddToViewport(0);
		// Collapsed until the page is actually shown.
		//
		// A UserWidget added to the viewport keeps its default visibility, which HIT-TESTS.
		// This host is a full-screen screen widget, so from the moment the page was built it
		// sat invisibly over the frontend and swallowed every click: Play, Battle Pass,
		// Locker Room, Title Card, Challenges and Servers all went dead. The giveaway in the
		// log is SetSelectedTab and OnTabSelected_cb firing while DisplayTabByIndex never
		// runs - the manager books the change, but the click never reached the tab button.
		//
		// The show path sets SelfHitTestInvisible and the hide path sets Collapsed; only
		// creation was left at the default. (2026-10-26)
		Created->SetVisibility(ESlateVisibility::Collapsed);
		RVLog::Line("RVTAB", std::string("standalone host created (collapsed until shown) ") + Class->GetName());
		return static_cast<UIGUI_ScreenBase*>(Created);
	}

	UIGUI_ScreenBase* GetOrCreateHudScreen(AIGUI_HUDBase* Hud, UClass* Class)
	{
		if (!Hud || !Class)
			return nullptr;
		UFunction* Fn = UObject::FindObject<UFunction>(
			"Function IGUserInterface.IGUI_HUDBase.GetOrCreateScreenInstance");
		if (!Fn)
		{
			RVLog::Line("RVTAB", "GetOrCreateScreenInstance not found");
			return nullptr;
		}
		unsigned char Soft[0x28] = {};
		if (!MakeSoftClass(Class, Soft))
			return nullptr;
		unsigned char Buf[0x30] = {};
		memcpy(Buf, Soft, 0x28);
		Hud->ProcessEvent(Fn, Buf);
		UIGUI_ScreenBase* Screen = *reinterpret_cast<UIGUI_ScreenBase**>(Buf + 0x28);
		RVLog::Line("RVTAB", std::string("HUD screen ") + Class->GetName() +
			" = " + (Screen ? "created" : "null"));
		return Screen;
	}

	UOverlay* FindHostContent(UIGUI_ScreenBase* Screen, std::string& Source)
	{
		if (!Screen || !Screen->WidgetTree || !Screen->WidgetTree->RootWidget)
			return nullptr;
		UWidget* Root = Screen->WidgetTree->RootWidget;
		if (UWidget* W = FindDescendantByName(Root, "Content"))
			if (W->IsA(UOverlay::StaticClass()))
			{
				Source = "Content";
				return static_cast<UOverlay*>(W);
			}
		if (Root->IsA(UOverlay::StaticClass()))
		{
			Source = "root";
			return static_cast<UOverlay*>(Root);
		}
		if (UWidget* W = FindDescendantByClass(Root, "Overlay"))
			if (W->IsA(UOverlay::StaticClass()))
			{
				Source = "first-overlay";
				return static_cast<UOverlay*>(W);
			}
		return nullptr;
	}

	// Empty the host screen's own form, but keep its background images. The
	// host is dedicated to rVclient, so the native form is not needed.
	void HideHostContent(UOverlay* Content)
	{
		if (!Content)
			return;
		TArray<UWidget*> Kids = Content->GetAllChildren();
		for (int32_t I = 0; I < Kids.Count(); ++I)
		{
			UWidget* W = Kids[I];
			if (!W || !IsLiveObject(W))
				continue;
			const std::string Name = W->GetName();
			const bool Keep = W->IsA(UImage::StaticClass()) ||
				Name.find("BG") != std::string::npos ||
				Name.find("Background") != std::string::npos;
			if (Keep)
			{
				RVLog::Line("RVTAB", "host content kept " + Name);
				continue;
			}
			g_Ui.HostHidden.push_back(FLive{});
			g_Ui.HostHidden.back().Set(W);
			W->SetVisibility(ESlateVisibility::Collapsed);
			RVLog::Line("RVTAB", "host content hidden " + Name);
		}
	}

	bool EnsureHostGroup(UIGUI_ScreenBase* Host, FString& Group)
	{
		if (!Host)
			return false;
		const wchar_t* Candidates[] = { L"InputGroup", L"Default" };
		for (const wchar_t* Name : Candidates)
		{
			FString Candidate(Name);
			if (Host->DoesInputGroupExist(Candidate))
			{
				Group = Candidate;
				g_Ui.HostGroupName = std::wstring(Name);
				RVLog::Line("RVTAB", std::string("host input group ") +
					Candidate.ToString());
				return true;
			}
		}
		FString Def = Host->GetDefaultInputGroupName();
		if (Def.IsValid() && Host->DoesInputGroupExist(Def))
		{
			Group = Def;
			g_Ui.HostGroupName = Def.wc_str() ? std::wstring(Def.wc_str()) : std::wstring();
			RVLog::Line("RVTAB", std::string("host input group default ") +
				Def.ToString());
			return true;
		}
		Group = FString(L"RVClientInputGroup");
		TArray<FString> Names;
		Names.Add(Group);
		FInputGroupOptions Options{};
		Host->CreateEmptyInputGroups(Names, Options);
		if (Host->DoesInputGroupExist(Group))
		{
			g_Ui.HostGroupName = L"RVClientInputGroup";
			RVLog::Line("RVTAB", "created host input group RVClientInputGroup");
			return true;
		}
		RVLog::Line("RVTAB", "host input group unavailable");
		return false;
	}

	void CaptureHostGroupWidgets(UIGUI_ScreenBase* Host, const FString& Group)
	{
		if (!g_Ui.HostNativeWidgets.empty())
			return;
		TArray<UIGUI_WidgetBase*> Existing = Host->GetWidgetsInInputGroup(Group);
		for (int32_t I = 0; I < Existing.Count(); ++I)
			if (Existing[I] && IsLiveObject(Existing[I]))
			{
				g_Ui.HostNativeWidgets.push_back(FLive{});
				g_Ui.HostNativeWidgets.back().Set(Existing[I]);
			}
		RVLog::Line("RVTAB", "host native input widgets captured=" +
			std::to_string(g_Ui.HostNativeWidgets.size()));
	}

	void RemoveHostNativeWidgets(UIGUI_ScreenBase* Host, const FString& Group)
	{
		for (FLive& L : g_Ui.HostNativeWidgets)
			if (UIGUI_WidgetBase* W = L.GetAs<UIGUI_WidgetBase>())
				Host->RemoveWidgetFromInputGroup(W, Group);
	}

	void AddHostWidget(UIGUI_ScreenBase* Host, const FString& Group,
		UIGUI_WidgetBase* W, bool BindSelect)
	{
		if (!Host || !W)
			return;
		W->bIsFocusable = true;
		W->SetIsEnabled(true);
		W->SetRenderOpacity(1.0f);
		W->SetCanReceiveInputEvents(true);
		W->SetCanBeNavigatedTo(true);
		W->SetCanBeNavigatedFrom(true);
		if (BindSelect)
			W->BindHandleOnSelectEventToSelectStandardAction();
		Host->AddWidgetToInputGroup(W, Group);
	}

	void PrepareMultiToggle(UWBP_Sheik_MultiToggle_C* Row)
	{
		if (!Row)
			return;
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
		if (Row->CurrentOptionTextBlock)
			Row->CurrentOptionTextBlock->SetVisibility(ESlateVisibility::Collapsed);
		Row->UpdateArrowsDisabled();
	}

	void SetIguiNav(UIGUI_WidgetBase* W, ENavigationDirection Direction,
		UIGUI_WidgetBase* Target)
	{
		if (W && Target)
			W->SetNavigationOverrideWidget(Direction, Target);
	}

	// The persistent manager keeps the selected tab as a direct object pointer,
	// not as a UFunction parameter. The NavigationTabManager layout puts
	// ActiveTab at 0x458; the persistent manager uses the same variables.
	// One guarded pointer read, with no C++ objects in scope. A function that unwinds an
	// object cannot contain __try (C2712), and GetName() returning a std::string does exactly
	// that to its caller - so the raw read lives here and the name compare happens outside.
	__declspec(noinline) UObject* ReadObjectPtrGuarded(void* Base, int Off)
	{
		if (!Base)
			return nullptr;
		__try
		{
			return *reinterpret_cast<UObject**>(reinterpret_cast<char*>(Base) + Off);
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
	}

	UObject* ManagerActiveTab()
	{
		UObject* M = g_Ui.Manager.Get();
		if (!M)
			return nullptr;
		UObject* P = ReadObjectPtrGuarded(M, 0x458);
		if (P && IsLiveObject(P) && P->Class &&
			P->Class->GetName() == "WBP_Sheik_Tab_Persistent_C")
			return P;
		return nullptr;
	}

	// The tabs widget and the manager keep direct pointers to the active tab.
	// Scan the widget memory for a WBP_Sheik_Tab_Persistent_C pointer. This
	// bypasses the unreliable GetIsSelected return and the zero-parameter
	// selection callbacks.
	UObject* FindTabPointer(UObject* Obj, int Start, int End, int* OutOff = nullptr)
	{
		if (!Obj)
			return nullptr;
		for (int Off = Start; Off < End; Off += 8)
		{
			UObject* P = ReadObjectPtrGuarded(Obj, Off);
			if (!P || !IsLiveObject(P))
				continue;
			UClass* C = P->Class;
			if (C && C->GetName() == "WBP_Sheik_Tab_Persistent_C")
			{
				if (OutOff)
					*OutOff = Off;
				return P;
			}
		}
		return nullptr;
	}

	bool TabIsSelectedRaw(UUserWidget* Tab, int* RawByte = nullptr)
	{
		if (!Tab)
			return false;
		// Not a one-time lookup: leaving a match reloads this blueprint, the old function is freed,
		// and calling it answered "not selected" every time - the page opened for a split second
		// and closed again. Checked once a second, looked up again when it has gone.
		static UFunction* Fn = nullptr;
		static ULONGLONG s_NextCheck = 0;
		const ULONGLONG Now = GetTickCount64();
		if (!Fn || Now >= s_NextCheck)
		{
			s_NextCheck = Now + 1000;
			if (Fn && (!IsLiveObject(Fn) || !Fn->IsA(UFunction::StaticClass()) || Fn->GetName() != "GetIsSelected"))
				Fn = nullptr;
			if (!Fn)
				Fn = UObject::FindObject<UFunction>(
					"Function WBP_Sheik_Tab_Persistent.WBP_Sheik_Tab_Persistent_C.GetIsSelected");
		}
		if (!Fn)
			return false;
		unsigned char Buf[16] = {};
		Tab->ProcessEvent(Fn, Buf);
		if (RawByte)
			*RawByte = Buf[0];
		return Buf[0] == 1;
	}

	bool IsOurInputWidget(UIGUI_WidgetBase* W)
	{
		if (!W)
			return false;
		for (FLive* L : { &g_Ui.ShowRow, &g_Ui.ModeFilterRow, &g_Ui.SortRow, &g_Ui.CommunityRow,
			&g_Ui.ActionButton })
			if (W == L->GetAs<UIGUI_WidgetBase>())
				return true;
		return false;
	}

	// The host screen needs a native input group with a focused widget to
	// count as the active screen. The page's own input layer drives the
	// rows; the native group only holds the action button.
	void RegisterPageInput(bool BindSelect, bool Focus)
	{
		UIGUI_ScreenBase* Host = g_Ui.HostScreen.GetAs<UIGUI_ScreenBase>();
		if (!Host || g_Ui.HostGroupName.empty())
			return;
		FString Group(g_Ui.HostGroupName.c_str());
		if (!Host->DoesInputGroupExist(Group))
		{
			if (!EnsureHostGroup(Host, Group))
				return;
		}
		RemoveHostNativeWidgets(Host, Group);
		// The server list is the native input anchor. The page's own input
		// layer drives the rows; the native group only needs a focused widget
		// so the host screen counts as the active screen.
		UIGUI_WidgetBase* Anchor = g_Ui.List.GetAs<UIGUI_WidgetBase>();
		if (BindSelect)
			for (FLive* L : { &g_Ui.ShowRow, &g_Ui.ModeFilterRow, &g_Ui.SortRow, &g_Ui.CommunityRow })
				PrepareMultiToggle(L->GetAs<UWBP_Sheik_MultiToggle_C>());
		AddHostWidget(Host, Group, Anchor, false);
		if (Anchor)
			Host->SetDefaultWidgetForInputGroup(Group, Anchor);
		if (Focus && Anchor)
		{
			g_LastPadButtons = 0;
			Host->SetFocusOnInputGroup(Group, Anchor, false, 0);
			Host->SetCurrentFocusOnWidget(Anchor);
			// An unmapped user index returns a game string with no data, and
			// ToString walks that data. Log only a valid string.
			FString UserGroup = Host->GetInputGroupForUserIndex(0);
			RVLog::Line("RVTAB", "host focus set, user group=" +
				(UserGroup.IsValid() ? UserGroup.ToString() : std::string("?")));
		}
	}

	void FocusHostPage()
	{
		UIGUI_ScreenBase* Host = g_Ui.HostScreen.GetAs<UIGUI_ScreenBase>();
		if (!Host)
			return;
		// The HUD transition normally calls this when a native screen opens.
		// This screen is shown directly, so take the input focus ourselves.
		Host->SetFocusOnScreen(false);
		RegisterPageInput(false, true);
		// Slate sends key events to the focused widget. The tab manager leaves
		// the focus on whatever the previous tab had, so without this the
		// first key press after the tab opens goes nowhere and a click is
		// needed before the page answers the keyboard.
		Host->SetKeyboardFocus();
		// Keep the persistent tab bar up; the host screen is a tab page behind
		// it, not a modal that replaces the frontend chrome.
		if (USheikFrontendPersistentScreen* P = g_Ui.PersistentScreen.GetAs<USheikFrontendPersistentScreen>())
		{
			P->DisablePersistentWidgets(false, false, false);
			// Keep the tab shortcuts live while the page is open. The page is a
			// tab, not a modal: 1 and 2 must leave it for another tab exactly
			// as they do from every other tab. Disabling tab input here left
			// the keys reaching the tab manager but with nothing moving.
			P->EnableTabInput(true, true);
			RVLog::Line("RVTAB", std::string("tab input kept on show, enabled=") +
				(P->IsTabInputEnabled() ? "1" : "0"));
		}
	}

	bool SettingsScreenVisibleScan()
	{
		UClass* Wanted = FindClassByName("WBP_Sheik_ScreenSettings_C");
		if (!Wanted)
			return false;
		auto& Objects = UObject::GetGlobalObjects();
		for (int32_t I = 0; I < Objects.Count(); ++I)
		{
			UObject* Object = Objects.GetByIndex(I);
			if (!Object || Object->Class != Wanted || !IsLiveObject(Object))
				continue;
			if (Object->GetName().rfind("Default__", 0) == 0)
				continue;
			if (static_cast<UUserWidget*>(Object)->IsVisible())
				return true;
		}
		return false;
	}

	// Asked from the key hook and the focus checks. The options menu opening or closing a fifth of a
	// second late changes nothing a player sees, so the answer is reused that long instead of
	// walking the object array on every call.
	bool SettingsScreenVisible()
	{
		static ULONGLONG s_At = 0;
		static bool s_Visible = false;
		const ULONGLONG Now = GetTickCount64();
		if (s_At && Now - s_At < 200)
			return s_Visible;
		s_At = Now;
		s_Visible = SettingsScreenVisibleScan();
		return s_Visible;
	}

	// The page takes the keyboard focus and the screen focus when it opens so
	// its keys work without a click. A hidden screen must give both back. The
	// frontend's tab keys (1/2) and the Escape settings menu are handled from
	// the persistent screen, and while a hidden host screen keeps the focus
	// those keys go to it instead, so the frontend stops answering until
	// something is clicked.
	void RestoreFrontendFocus(const char* Why)
	{
		UIGUI_ScreenBase* Host = g_Ui.HostScreen.GetAs<UIGUI_ScreenBase>();
		USheikFrontendPersistentScreen* P =
			g_Ui.PersistentScreen.GetAs<USheikFrontendPersistentScreen>();
		if (!Host || !P)
			return;
		const bool WasReturnToPlay = g_Ui.ReturnToPlay;
		g_Ui.ReturnToPlay = false;
		// An open options menu owns the keyboard. The page only closes from the
		// pad's B or a queue, so this is not expected, but leave the menu alone
		// if it is up.
		if (SettingsScreenVisible())
		{
			RVLog::Line("RVTAB", std::string("focus restore skipped (") + Why +
				"): settings screen is open");
			return;
		}
		if (!Host->HasKeyboardFocus())
		{
			RVLog::Line("RVTAB", std::string("focus restore skipped (") + Why +
				"): host does not hold the focus");
			return;
		}
		if (WasReturnToPlay)
		{
			// The tab manager has just shown the Play screen. That screen's own
			// input group has to keep the screen focus; taking it for the
			// persistent screen puts the tab bar's group in charge and the Play
			// button stops answering arrows and Enter. Only the Slate keyboard
			// focus has to leave the hidden host, and Escape and the tab digits
			// are handled by the persistent screen.
			UObject* LandingObj = FindVisibleLiveByClass("WBP_Sheik_ScreenLandingPage_C");
			UIGUI_ScreenBase* Landing = nullptr;
			if (LandingObj && LandingObj->IsA(UIGUI_ScreenBase::StaticClass()))
				Landing = static_cast<UIGUI_ScreenBase*>(LandingObj);
			if (Landing)
				Landing->SetFocusOnScreen(false);
		}
		// The healthy frontend has no widget holding Slate keyboard focus: the
		// game viewport has it, and the frontend's input system handles the
		// keys. Giving it to the persistent screen instead takes every key away
		// from the game and the whole menu goes dead. Clear it to the viewport,
		// which is the same state the frontend is in before the page opens.
		if (UWidgetBlueprintLibrary* Lib = WidgetLib())
			Lib->SetFocusToGameViewport();
		else
			P->SetKeyboardFocus();
	}

	// ---------------------------------------------------------------- Server page
	// A full page for choosing where to play, built from native widgets:
	//   - a toolbar of settings toggles (show, mode, sort, community servers),
	//   - the server list on the left (Social panel player rows, grouped with
	//     the row's own header line),
	//   - the focused server on the right: a settings description panel, one
	//     row per mode with its live status, and the matchmake button,
	//   - a footer with the account, the last status and the controls.
	// The data and the wording come from ServerBrowserModel, which follows the
	// rVclient launcher's Servers page.
	USheikMatchmakingCallbacks* FindMatchmakingCallbacks();

	namespace SB = ServerBrowserModel;

	constexpr float kLeftX = 90.0f;
	constexpr float kSplitX = 960.0f;
	constexpr float kRightX = 90.0f;
	constexpr float kPageW = 1920.0f;
	constexpr float kPageH = 1080.0f;
	constexpr float kToolbarY = 135.0f;
	constexpr float kToolbarStep = 62.0f;
	constexpr float kBodyY = 275.0f;
	constexpr float kFooterY = 955.0f;

	const char* const kCommunityNames[] = { "Use all", "Up-to-date only", "Never use" };

	UClass* PageClass(const char* Name, const wchar_t* Path)
	{
		UClass* Class = FindClassByName(Name);
		if (!Class)
			Class = LoadClassByPath(Path);
		RVLog::Line("RVTAB", std::string("page class ") + Name + " " + (Class ? "ok" : "missing"));
		return Class;
	}

	UUserWidget* CreateOf(UClass* Class)
	{
		if (!Class || !WidgetLib())
			return nullptr;
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		APlayerController* PC = (GS && World) ? GS->GetPlayerController(World, 0) : nullptr;
		if (!World || !PC)
			return nullptr;
		return WidgetLib()->Create(World, Class, PC);
	}

	UOverlaySlot* Place(UOverlay* Parent, UWidget* W, float Left, float Top, float Right, float Bottom,
		EHorizontalAlignment H, EVerticalAlignment V)
	{
		if (!Parent || !W)
			return nullptr;
		UOverlaySlot* Slot = Parent->AddChildToOverlay(W);
		if (!Slot)
			return nullptr;
		Slot->SetHorizontalAlignment(H);
		Slot->SetVerticalAlignment(V);
		FMargin M{};
		M.Left = Left;
		M.Top = Top;
		M.Right = Right;
		M.Bottom = Bottom;
		Slot->SetPadding(M);
		return Slot;
	}

	void SetTextIf(UTextBlock* T, const std::string& Text)
	{
		if (T)
			T->SetText(MakeText(Text));
	}

	FSlateColor SlateOf(const FLinearColor& C)
	{
		FSlateColor S{};
		memset(&S, 0, sizeof(S));
		S.SpecifiedColor = C;
		return S;
	}

	int ToneIndex(SB::Tone T)
	{
		switch (T)
		{
		case SB::Tone::Open: return 0;
		case SB::Tone::Busy: return 1;
		case SB::Tone::Wait: return 2;
		default: return 3;
		}
	}

	// The player row's own palette: online for open lobbies, in-party for a
	// running match, recent-player for a server getting ready, offline for
	// offline. Read once from the first row.
	void CaptureRowColors(UWBP_Sheik_Social_PlayerInfo_C* Row)
	{
		if (g_Ui.HaveColors || !Row)
			return;
		g_Ui.ToneColor[0] = Row->OnlineColor.SpecifiedColor;
		g_Ui.ToneColor[1] = Row->InPartyColor.SpecifiedColor;
		g_Ui.ToneColor[2] = Row->RecentPlayerColor.SpecifiedColor;
		g_Ui.ToneColor[3] = Row->OfflineColor.SpecifiedColor;
		g_Ui.HaveColors = true;
		for (int I = 0; I < 4; ++I)
		{
			const FLinearColor& C = g_Ui.ToneColor[I];
			char Buf[96];
			sprintf_s(Buf, "row color %d = %.2f %.2f %.2f %.2f", I, C.R, C.G, C.B, C.A);
			RVLog::Line("RVTAB", Buf);
		}
	}

	std::vector<UObject*> g_OurRows;

	void FillSlot(UWidget* W)
	{
		if (!W || !W->Slot)
			return;
		if (W->Slot->IsA(UOverlaySlot::StaticClass()))
		{
			static_cast<UOverlaySlot*>(W->Slot)->SetHorizontalAlignment(EHorizontalAlignment::HAlign_Fill);
			static_cast<UOverlaySlot*>(W->Slot)->SetVerticalAlignment(EVerticalAlignment::VAlign_Fill);
		}
		else if (W->Slot->IsA(UHorizontalBoxSlot::StaticClass()))
		{
			FSlateChildSize Size{};
			Size.Value = 1.0f;
			Size.SizeRule = ESlateSizeRule::Fill;
			static_cast<UHorizontalBoxSlot*>(W->Slot)->SetSize(Size);
		}
		else if (W->Slot->IsA(UVerticalBoxSlot::StaticClass()))
			static_cast<UVerticalBoxSlot*>(W->Slot)->SetHorizontalAlignment(EHorizontalAlignment::HAlign_Fill);
	}

	void SetBoxWidth(UWidget* Root, const char* Name, float Width)
	{
		if (UWidget* Box = FindDescendantByName(Root, Name))
			if (Box->IsA(USizeBox::StaticClass()))
				static_cast<USizeBox*>(Box)->SetWidthOverride(Width);
	}

	// The player row is sized for the Social panel. Widen its size boxes,
	// stretch its frame images to the new width, and let the status text
	// take the free space so the right-hand text sits at the right edge.
	void FitRow(UWidget* Root, float Width)
	{
		SetBoxWidth(Root, "SizeBox_3", Width);
		SetBoxWidth(Root, "SizeBox_2", Width - 40.0f);
		SetBoxWidth(Root, "SizeBox_1", Width - 60.0f);
		for (const char* Name : { "MainBG", "MainBodyBG", "BorderBG", "FocusBorder", "VerticalBox_385",
			"HorizontalBox_352", "StatusText" })
			FillSlot(FindDescendantByName(Root, Name));
		if (UWidget* Right = FindDescendantByName(Root, "LastSeenText"))
			if (Right->Slot && Right->Slot->IsA(UHorizontalBoxSlot::StaticClass()))
				static_cast<UHorizontalBoxSlot*>(Right->Slot)->SetHorizontalAlignment(EHorizontalAlignment::HAlign_Right);
	}

	UWBP_Sheik_Social_PlayerInfo_C* NewRow(FLive& ListLive, float Width)
	{
		UWBP_Sheik_ScrollableVerticalList_C* List = ListLive.GetAs<UWBP_Sheik_ScrollableVerticalList_C>();
		if (!List || !List->ContentVerticalBox || !g_Ui.RowClass)
			return nullptr;
		auto* Row = static_cast<UWBP_Sheik_Social_PlayerInfo_C*>(CreateOf(g_Ui.RowClass));
		if (!Row)
			return nullptr;
		g_OurRows.push_back(Row);
		if (UVerticalBoxSlot* Slot = List->ContentVerticalBox->AddChildToVerticalBox(Row))
		{
			FMargin M{};
			M.Bottom = 4.0f;
			Slot->SetPadding(M);
		}
		if (Row->WidgetTree && Row->WidgetTree->RootWidget)
			FitRow(Row->WidgetTree->RootWidget, Width);
		if (Row->PlatformImage) Row->PlatformImage->SetVisibility(ESlateVisibility::Collapsed);
		if (Row->BlockedStatus) Row->BlockedStatus->SetVisibility(ESlateVisibility::Collapsed);
		if (Row->HeaderHoriz) Row->HeaderHoriz->SetVisibility(ESlateVisibility::Collapsed);
		if (Row->FocusBorder) Row->FocusBorder->SetVisibility(ESlateVisibility::Collapsed);
		if (Row->LastSeenText) Row->LastSeenText->SetVisibility(ESlateVisibility::Visible);
		Row->SetVisibility(ESlateVisibility::Visible);
		CaptureRowColors(Row);
		return Row;
	}

	// Writes one row. The signature skips the widget calls when nothing
	// changed, so the once-a-second refresh does not touch the Slate tree.
	void FillRow(UWBP_Sheik_Social_PlayerInfo_C* Row, std::string& Sig, const std::string& Header,
		const std::string& Name, const std::string& Status, const std::string& Right, SB::Tone Tone,
		bool Focused, bool Marked, bool Dim)
	{
		if (!Row)
			return;
		const std::string New = Header + "\x1f" + Name + "\x1f" + Status + "\x1f" + Right + "\x1f" +
			std::to_string(ToneIndex(Tone)) + (Focused ? "F" : "") + (Marked ? "M" : "") + (Dim ? "D" : "");
		if (New == Sig)
			return;
		Sig = New;
		Row->SetVisibility(ESlateVisibility::Visible);
		if (Row->HeaderHoriz)
			Row->HeaderHoriz->SetVisibility(Header.empty() ? ESlateVisibility::Collapsed
				: ESlateVisibility::SelfHitTestInvisible);
		SetTextIf(Row->HeaderText, Header);
		SetTextIf(Row->NameText, Name);
		SetTextIf(Row->StatusText, Status);
		SetTextIf(Row->LastSeenText, Right);
		if (g_Ui.HaveColors && Row->StatusText)
			Row->StatusText->SetColorAndOpacity(SlateOf(g_Ui.ToneColor[ToneIndex(Tone)]));
		if (Row->FocusBorder)
		{
			Row->FocusBorder->SetVisibility(Focused || Marked ? ESlateVisibility::HitTestInvisible
				: ESlateVisibility::Collapsed);
			Row->FocusBorder->SetRenderOpacity(Focused ? 1.0f : 0.45f);
		}
		Row->SetRenderOpacity(Dim ? 0.55f : 1.0f);
	}

	void HideRow(UWBP_Sheik_Social_PlayerInfo_C* Row, std::string& Sig)
	{
		if (!Row || Sig == "-")
			return;
		Sig = "-";
		Row->SetVisibility(ESlateVisibility::Collapsed);
	}

	UWBP_Sheik_MultiToggle_C* MakeToolbarRow(UOverlay* Content, const wchar_t* Label, int Column, int Line)
	{
		const float Y = kToolbarY + Line * kToolbarStep;
		UWBP_Sheik_MultiToggle_C* Row = Column == 0
			? MakeRow(Content, Label, (int)Y, EHorizontalAlignment::HAlign_Fill, (int)kLeftX, (int)(kPageW - kSplitX + 20))
			: MakeRow(Content, Label, (int)Y, EHorizontalAlignment::HAlign_Fill, (int)kSplitX, (int)kRightX);
		return Row;
	}

	bool BuildServerPage(UOverlay* Content)
	{
		UClass* ListClass = PageClass("WBP_Sheik_ScrollableVerticalList_C",
			L"/Game/UI/Widgets/WBP_Sheik_ScrollableVerticalList.WBP_Sheik_ScrollableVerticalList_C");
		g_Ui.RowClass = PageClass("WBP_Sheik_Social_PlayerInfo_C",
			L"/Game/UI/Frontend/Widgets/Social/PlayerList/WBP_Sheik_Social_PlayerInfo.WBP_Sheik_Social_PlayerInfo_C");
		UClass* PanelClass = PageClass("WBP_Sheik_Settings_DescriptionPanel_C",
			L"/Game/UI/Frontend/Widgets/Settings/WBP_Sheik_Settings_DescriptionPanel.WBP_Sheik_Settings_DescriptionPanel_C");
		UClass* SeparatorClass = PageClass("WBP_Sheik_Social_PlayerListSeparator_C",
			L"/Game/UI/Frontend/Widgets/Social/PlayerList/WBP_Sheik_Social_PlayerListSeparator.WBP_Sheik_Social_PlayerListSeparator_C");
		if (!ListClass || !g_Ui.RowClass || !PanelClass || !SeparatorClass)
			return false;

		g_Ui.ShowRow.Set(MakeToolbarRow(Content, L"SHOW", 0, 0));
		g_Ui.SortRow.Set(MakeToolbarRow(Content, L"SORT", 1, 0));
		g_Ui.ModeFilterRow.Set(MakeToolbarRow(Content, L"MODE", 0, 1));
		g_Ui.CommunityRow.Set(MakeToolbarRow(Content, L"COMMUNITY SERVERS", 1, 1));
		// A self-hosted community has only its own servers: nothing to tell apart.
		if (UWidget* Row = g_Ui.CommunityRow.GetAs<UWidget>())
			Row->SetVisibility(ESlateVisibility::Collapsed);

		UUserWidget* List = CreateOf(ListClass);
		Place(Content, List, kLeftX, kBodyY, kPageW - kSplitX + 20.0f, kPageH - kFooterY + 15.0f,
			EHorizontalAlignment::HAlign_Fill, EVerticalAlignment::VAlign_Fill);
		g_Ui.List.Set(List);

		// The description panel is the first item of the mode list, so a long
		// description pushes the modes down instead of covering them.
		UUserWidget* Modes = CreateOf(ListClass);
		Place(Content, Modes, kSplitX, kBodyY, kRightX, kPageH - kFooterY + 15.0f,
			EHorizontalAlignment::HAlign_Fill, EVerticalAlignment::VAlign_Fill);
		g_Ui.ModeList.Set(Modes);
		UUserWidget* Panel = CreateOf(PanelClass);
		if (auto* ModeList = static_cast<UWBP_Sheik_ScrollableVerticalList_C*>(Modes))
			if (ModeList->ContentVerticalBox && Panel)
				if (UVerticalBoxSlot* Slot = ModeList->ContentVerticalBox->AddChildToVerticalBox(Panel))
				{
					FMargin M{};
					M.Bottom = 14.0f;
					Slot->SetPadding(M);
				}
		if (Panel && Panel->WidgetTree && Panel->WidgetTree->RootWidget)
			SetBoxWidth(Panel->WidgetTree->RootWidget, "SizeBox_57", kPageW - kSplitX - kRightX - 80.0f);
		g_Ui.Panel.Set(Panel);

		UUserWidget* Footer = CreateOf(SeparatorClass);
		Place(Content, Footer, kLeftX, kFooterY, kRightX, 0.0f,
			EHorizontalAlignment::HAlign_Fill, EVerticalAlignment::VAlign_Top);
		g_Ui.Footer.Set(Footer);
		UUserWidget* Hints = CreateOf(SeparatorClass);
		Place(Content, Hints, kLeftX, kFooterY + 30.0f, kRightX, 0.0f,
			EHorizontalAlignment::HAlign_Fill, EVerticalAlignment::VAlign_Top);
		g_Ui.Hints.Set(Hints);
		// Each hint line gets its own full-width row under the account line.
		// Sharing the account line or the narrow right column made the gamepad
		// hints shrink and overlap the status text on a large window.
		UUserWidget* KeyHints = CreateOf(SeparatorClass);
		Place(Content, KeyHints, kLeftX, kFooterY + 60.0f, kRightX, 0.0f,
			EHorizontalAlignment::HAlign_Fill, EVerticalAlignment::VAlign_Top);
		g_Ui.KeyHints.Set(KeyHints);
		UUserWidget* QueueHint = CreateOf(SeparatorClass);
		Place(Content, QueueHint, kLeftX, kFooterY + 90.0f, kRightX, 0.0f,
			EHorizontalAlignment::HAlign_Fill, EVerticalAlignment::VAlign_Top);
		g_Ui.QueueHint.Set(QueueHint);
		if (auto* Sep = static_cast<UWBP_Sheik_Social_PlayerListSeparator_C*>(QueueHint))
			Sep->SetVisibility(ESlateVisibility::Collapsed);

		if (!g_Ui.ShowRow.Get() || !g_Ui.SortRow.Get() || !g_Ui.ModeFilterRow.Get() ||
			!g_Ui.CommunityRow.Get() || !List || !Panel || !Modes ||
			!Footer || !Hints || !KeyHints)
			return false;

		// The list rows must take the mouse wheel; the panel and separators
		// only show text.
		List->SetVisibility(ESlateVisibility::Visible);
		Modes->SetVisibility(ESlateVisibility::Visible);
		Panel->SetVisibility(ESlateVisibility::HitTestInvisible);
		Footer->SetVisibility(ESlateVisibility::HitTestInvisible);
		Hints->SetVisibility(ESlateVisibility::HitTestInvisible);
		KeyHints->SetVisibility(ESlateVisibility::HitTestInvisible);
		// The separators are only used for their text style.
		for (UUserWidget* Sep : { Footer, Hints, KeyHints })
			if (Sep->WidgetTree && Sep->WidgetTree->RootWidget)
				for (const char* Name : { "BG", "GroupingImage", "Image_607" })
					if (UWidget* W = FindDescendantByName(Sep->WidgetTree->RootWidget, Name))
						W->SetVisibility(ESlateVisibility::Collapsed);
		return true;
	}

	// ---------------------------------------------------------------- page state

	std::string ModeFilter()
	{
		const std::vector<std::string> Modes = SB::KnownModes();
		return g_Ui.ModeIndex > 0 && g_Ui.ModeIndex <= (int)Modes.size() ? Modes[g_Ui.ModeIndex - 1] : "";
	}

	int CommunityIndex(const SB::Account& A)
	{
		return A.OfficialOnly ? 2 : (A.RequireUpdated ? 1 : 0);
	}

	const SB::Entry* FocusedEntry()
	{
		if (g_Ui.ListFocus < 0 || g_Ui.ListFocus >= (int)g_Ui.RowEntries.size())
			return nullptr;
		const int E = g_Ui.RowEntries[g_Ui.ListFocus];
		return E >= 0 && E < (int)g_Ui.Entries.size() ? &g_Ui.Entries[E] : nullptr;
	}

	// The mode the right side acts on: the focused mode row, else the
	// remembered choice, else the mode filter, else the first open mode.
	const SB::ModeView* ChosenMode(const SB::Entry& E)
	{
		if (const SB::ModeView* M = SB::FindMode(E, g_Ui.SelectedMode))
			return M;
		if (const SB::ModeView* M = SB::FindMode(E, ModeFilter()))
			return M;
		for (const SB::ModeView& M : E.Modes)
			if (M.Joinable)
				return &M;
		return E.Modes.empty() ? nullptr : &E.Modes.front();
	}

	std::string Upper(std::string V)
	{
		for (char& C : V)
			if (C >= 'a' && C <= 'z')
				C = (char)(C - 'a' + 'A');
		return V;
	}

	std::string EntryName(const SB::Entry& E)
	{
		std::string Name = E.Name;
		if (E.FavoriteRank >= 0)
			Name += "  [" + std::to_string(E.FavoriteRank + 1) + "]";
		if (E.Selected)
			Name += "  - current";
		return Name;
	}

	std::string PanelText(const SB::Entry& E, const SB::Account& A, const SB::ModeView* Mode)
	{
		std::vector<std::string> Lines;
		Lines.push_back(E.Sub);
		if (E.Kind == SB::EntryKind::Auto)
		{
			Lines.push_back("Recommended. Weighs every server and the players already waiting to put you where the match will fill.");
		}
		// The panel is narrow. Each fact gets its own line so the automatic
		// wrap does not leave "5 of 5" at the end of one line and "modes open"
		// at the start of the next.
		const std::string PlayersText = std::to_string(E.Players) +
			(E.Players == 1 ? " player online" : " players online");
		if (E.PingMs >= 0)
			Lines.push_back("Ping " + SB::PingText(E.PingMs) + " - " + PlayersText);
		if (E.ModesTotal > 0)
			Lines.push_back(std::to_string(E.ModesOpen) + " of " +
				std::to_string(E.ModesTotal) + " modes open" +
				(E.PingMs < 0 ? " - " + PlayersText : std::string()));
		if (E.Kind == SB::EntryKind::Community && !E.Kit.empty())
			Lines.push_back("Server kit " + E.Kit + (E.KitOutdated
				? " - outdated" + (A.LatestKit.empty() ? std::string() : ", latest is " + A.LatestKit)
				: " - up to date"));
		if (E.Hidden)
			Lines.push_back(A.OfficialOnly && E.Kind == SB::EntryKind::Community
				? "Hidden: community servers are turned off (COMMUNITY SERVERS above)."
				: "Hidden: matchmaking never uses it. Select it again to turn it on, or choose TURN ON below.");
		else if (E.Skipped)
			Lines.push_back("Skipped: matchmaking avoids community servers with an outdated kit.");
		if (E.FavoriteRank >= 0)
			Lines.push_back("Preferred server #" + std::to_string(E.FavoriteRank + 1) + ".");
		if (!A.LeaderName.empty())
			Lines.push_back("Your party leader " + A.LeaderName + " chooses the server.");
		else if (E.Selected)
			Lines.push_back("This is your current matchmaking choice.");
		else
			Lines.push_back("Matchmake switches your matchmaking choice to this server.");
		if (Mode)
		{
			Lines.push_back("");
			// Mode name and availability on one line, the best server on the
			// next, the joining note on its own line. As one line it wrapped
			// in the middle of the server name.
			Lines.push_back(Mode->Mode + ": " + Mode->Headline);
			if (!Mode->Detail.empty())
				Lines.push_back(Mode->Detail);
			if (!Mode->Extra.empty())
				Lines.push_back(Mode->Extra);
		}
		std::string Out;
		for (size_t I = 0; I < Lines.size(); ++I)
			if (!Lines[I].empty() || I + 1 < Lines.size())
				Out += (Out.empty() ? "" : "\n") + Lines[I];
		return Out;
	}

	std::string ClockText(int Seconds)
	{
		if (Seconds < 0)
			return "";
		const int Minutes = Seconds / 60;
		const int Rest = Seconds % 60;
		return std::to_string(Minutes) + ":" + (Rest < 10 ? "0" : "") + std::to_string(Rest);
	}

	// One short line for the queue hint. The backend's queue_status is only
	// sent on the gather path; the old path keeps the existing hint.
	std::string QueueText(const QueueStatus& Q)
	{
		if (Q.State == "placed")
			return "Match found - joining...";
		if (Q.State == "launching")
			return Q.Players > 0
				? "Launching now - " + std::to_string(Q.Players) + " players"
				: "Launching now";
		std::string Text = Q.State == "planned" ? "Match forming" : "Searching";
		if (Q.Players > 0)
		{
			Text += ": " + std::to_string(Q.Players);
			if (Q.Target > Q.Players)
				Text += " of " + std::to_string(Q.Target);
			Text += " players";
		}
		if (Q.LaunchIn >= 0)
			Text += ", launch in " + ClockText(Q.LaunchIn);
		else if (Q.WaitSec > 0)
			Text += ", " + ClockText(Q.WaitSec) + " waiting";
		// Waiting for the region's next lobby (owner 2026-10-30): players cancelled after a minute without this.
		if (Q.Why == "match-running")
			Text += Q.NextLobbyIn > 0
				? " - a match is running, the next lobby opens in about " + std::to_string((Q.NextLobbyIn + 30) / 60) + " min"
				: " - a match is running, you're in as soon as the next lobby opens";
		else if (Q.Why == "ping-limit")
			Text += " - all servers above your max ping";
		else if (Q.Why == "no-server")
			Text += " - no server for this mode";
		return Text;
	}

	void RenderToolbar(const SB::Account& A)
	{
		const std::string Sig = std::to_string(g_Ui.ShowIndex) + "|" + std::to_string(g_Ui.ModeIndex) + "|" +
			std::to_string(g_Ui.SortIndex) + "|" + std::to_string(CommunityIndex(A)) + "|" +
			std::to_string((int)g_Ui.Focus) + "|" + std::to_string(g_Ui.ToolbarFocus);
		if (Sig == g_Ui.ToolbarSig)
			return;
		const bool First = g_Ui.ToolbarSig.empty();
		g_Ui.ToolbarSig = Sig;
		auto Fill = [&](FLive& L, const std::vector<std::string>& Names, int Index, int Slot,
			const char* Label)
		{
			UWBP_Sheik_MultiToggle_C* Row = L.GetAs<UWBP_Sheik_MultiToggle_C>();
			if (!Row)
				return;
			if (First || Row->CurrentOptionIndex != Index)
			{
				std::vector<FText> Options;
				for (const std::string& N : Names)
					Options.push_back(MakeText(N));
				SetRowOptions(Row, Options, Index);
			}
			SetToolbarLabelValue(Row, Label, Names[Index]);
			const bool Focused = g_Ui.Focus == Column::Toolbar && g_Ui.ToolbarFocus == Slot;
			if (!g_Ui.ToolbarFocusSet[Slot] || g_Ui.ToolbarFocusValue[Slot] != Focused)
			{
				g_Ui.ToolbarFocusSet[Slot] = true;
				g_Ui.ToolbarFocusValue[Slot] = Focused;
				Row->SetWidgetFocus(Focused);
			}
		};
		std::vector<std::string> Shows, Sorts, Modes{ "Any mode" }, Community;
		for (int I = 0; I < (int)SB::Show::Count; ++I) Shows.push_back(SB::ShowName((SB::Show)I));
		for (int I = 0; I < (int)SB::Sort::Count; ++I) Sorts.push_back(SB::SortName((SB::Sort)I));
		for (const std::string& M : SB::KnownModes()) Modes.push_back(M);
		for (const char* C : kCommunityNames) Community.push_back(C);
		// Toolbar focus order follows the reading order: SHOW, SORT, MODE,
		// COMMUNITY SERVERS.
		Fill(g_Ui.ShowRow, Shows, g_Ui.ShowIndex, 0, "SHOW");
		Fill(g_Ui.SortRow, Sorts, g_Ui.SortIndex, 1, "SORT");
		Fill(g_Ui.ModeFilterRow, Modes, g_Ui.ModeIndex, 2, "MODE");
		Fill(g_Ui.CommunityRow, Community, CommunityIndex(A), 3, "COMMUNITY SERVERS");
	}

	void ScrollIntoView(FLive& ListLive, UWidget* Row)
	{
		UWBP_Sheik_ScrollableVerticalList_C* List = ListLive.GetAs<UWBP_Sheik_ScrollableVerticalList_C>();
		if (List && List->RootScrollBox && Row)
			List->RootScrollBox->ScrollWidgetIntoView(Row, true, EDescendantScrollDestination::IntoView, 8.0f);
	}

	void RenderBrowser()
	{
		if (!g_Ui.PageBuilt)
			return;
		const Snapshot S = CopyState();
		const SB::Account A = MergedAccount(S);
		const uint64_t Now = GetTickCount64();
		g_Ui.Entries = SB::BuildEntries(A, S.Servers, Now);
		const std::string Mode = ModeFilter();
		g_Ui.Items = SB::BuildList(g_Ui.Entries, (SB::Show)g_Ui.ShowIndex, Mode, (SB::Sort)g_Ui.SortIndex);

		// Rows follow the list; a header item becomes the next row's header.
		std::vector<std::pair<std::string, int>> Rows;
		std::string PendingHeader;
		for (const SB::ListItem& It : g_Ui.Items)
		{
			if (It.Header)
				PendingHeader = It.Title;
			else
			{
				Rows.emplace_back(PendingHeader, It.EntryIndex);
				PendingHeader.clear();
			}
		}
		g_Ui.RowEntries.clear();
		for (const auto& R : Rows)
			g_Ui.RowEntries.push_back(R.second);

		// Keep the focus on the same server when the order changes.
		int Focus = -1;
		for (int I = 0; I < (int)Rows.size(); ++I)
			if (g_Ui.Entries[Rows[I].second].Key == g_Ui.SelectedKey)
				Focus = I;
		if (Focus < 0)
			Focus = (std::min)((std::max)(g_Ui.ListFocus, 0), (std::max)((int)Rows.size() - 1, 0));
		const bool FocusMoved = Focus != g_Ui.ListFocus;
		g_Ui.ListFocus = Focus;
		const SB::Entry* E = FocusedEntry();
		if (E)
			g_Ui.SelectedKey = E->Key;

		while (g_Ui.ListRows.size() < Rows.size())
		{
			UWBP_Sheik_Social_PlayerInfo_C* Row = NewRow(g_Ui.List, kSplitX - kLeftX - 40.0f);
			if (!Row)
				break;
			FLive L;
			L.Set(Row);
			g_Ui.ListRows.push_back(L);
			g_Ui.ListRowSig.push_back(std::string());
		}
		for (size_t I = 0; I < g_Ui.ListRows.size(); ++I)
		{
			auto* Row = g_Ui.ListRows[I].GetAs<UWBP_Sheik_Social_PlayerInfo_C>();
			if (I >= Rows.size())
			{
				HideRow(Row, g_Ui.ListRowSig[I]);
				continue;
			}
			const SB::Entry& Item = g_Ui.Entries[Rows[I].second];
			SB::Tone Tone = Item.Best;
			if (!Mode.empty())
				if (const SB::ModeView* V = SB::FindMode(Item, Mode))
					Tone = V->State;
			if (Item.Hidden || Item.Skipped)
				Tone = SB::Tone::Down;
			const bool Focused = g_Ui.Focus == Column::List && (int)I == g_Ui.ListFocus;
			const bool Selected = !g_Ui.SelectedServerKey.empty() &&
				Item.Key == g_Ui.SelectedServerKey;
			const bool Marked = Selected ||
				(g_Ui.Focus != Column::List && (int)I == g_Ui.ListFocus);
			std::string Right = Item.Kind == SB::EntryKind::Private ? "VPN" : SB::PingText(Item.PingMs);
			FillRow(Row, g_Ui.ListRowSig[I], Rows[I].first, EntryName(Item), SB::Summary(Item, Mode),
				Right, Tone, Focused, Marked, Item.Hidden || Item.Skipped);
		}
		(void)FocusMoved;
		if (g_Ui.ListFocus != g_Ui.ScrolledList && g_Ui.ListFocus < (int)g_Ui.ListRows.size())
		{
			g_Ui.ScrolledList = g_Ui.ListFocus;
			ScrollIntoView(g_Ui.List, g_Ui.ListRows[g_Ui.ListFocus].GetAs<UWidget>());
		}

		// Right side: the focused server.
		const SB::ModeView* Chosen = E ? ChosenMode(*E) : nullptr;
		if (Chosen)
			g_Ui.SelectedMode = Chosen->Mode;
		if (E)
		{
			int ModeIndex = 0;
			for (int I = 0; I < (int)E->Modes.size(); ++I)
				if (Chosen && E->Modes[I].Mode == Chosen->Mode)
					ModeIndex = I;
			if (g_Ui.Focus != Column::Modes)
				g_Ui.ModeFocus = ModeIndex;
			g_Ui.ModeFocus = (std::min)(g_Ui.ModeFocus, (std::max)((int)E->Modes.size() - 1, 0));
		}

		if (auto* Panel = g_Ui.Panel.GetAs<UWBP_Sheik_Settings_DescriptionPanel_C>())
		{
			const std::string Title = E ? Upper(E->Name) : std::string("NO SERVERS");
			const std::string Body = E ? PanelText(*E, A, Chosen)
				: (S.HaveServers ? "Nothing matches this view. Change SHOW or MODE above."
					: (S.LoginDone && !S.LoginOk ? "Not signed in: " + S.Error : "Loading the server list..."));
			const std::string Sig = Title + "\x1f" + Body;
			if (Sig != g_Ui.PanelSig)
			{
				g_Ui.PanelSig = Sig;
				SetTextIf(Panel->Title, Title);
				SetTextIf(Panel->Text, Body);
			}
		}

		const size_t ModeCount = E ? E->Modes.size() : 0;
		while (g_Ui.ModeRows.size() < ModeCount)
		{
			UWBP_Sheik_Social_PlayerInfo_C* Row = NewRow(g_Ui.ModeList, kPageW - kSplitX - kRightX - 40.0f);
			if (!Row)
				break;
			FLive L;
			L.Set(Row);
			g_Ui.ModeRows.push_back(L);
			g_Ui.ModeRowSig.push_back(std::string());
		}
		for (size_t I = 0; I < g_Ui.ModeRows.size(); ++I)
		{
			auto* Row = g_Ui.ModeRows[I].GetAs<UWBP_Sheik_Social_PlayerInfo_C>();
			if (I >= ModeCount)
			{
				HideRow(Row, g_Ui.ModeRowSig[I]);
				continue;
			}
			const SB::ModeView& M = E->Modes[I];
			std::string Status = M.Headline + (M.Short.empty() ? "" : " - " + M.Short);
			if (!M.Extra.empty())
				Status += " (+ spare server in a match)";
			const bool Focused = g_Ui.Focus == Column::Modes && (int)I == g_Ui.ModeFocus;
			const bool Marked = g_Ui.Focus != Column::Modes && Chosen && M.Mode == Chosen->Mode;
			FillRow(Row, g_Ui.ModeRowSig[I], I == 0 ? std::string("MODES") : std::string(), M.Mode, Status,
				M.Players > 0 ? std::to_string(M.Players) + (M.Players == 1 ? " player" : " players") : "",
				M.State, Focused, Marked, false);
		}

		// A new server shows its description from the top; a focused mode
		// row is kept in view.
		if (E && E->Key != g_Ui.ScrolledModesKey)
		{
			g_Ui.ScrolledModesKey = E->Key;
			g_Ui.ScrolledMode = -1;
			if (auto* ModeList = g_Ui.ModeList.GetAs<UWBP_Sheik_ScrollableVerticalList_C>())
				if (ModeList->RootScrollBox)
					ModeList->RootScrollBox->ScrollToStart();
		}
		if (g_Ui.Focus == Column::Modes && g_Ui.ModeFocus != g_Ui.ScrolledMode &&
			g_Ui.ModeFocus < (int)g_Ui.ModeRows.size())
		{
			g_Ui.ScrolledMode = g_Ui.ModeFocus;
			ScrollIntoView(g_Ui.ModeList, g_Ui.ModeRows[g_Ui.ModeFocus].GetAs<UWidget>());
		}

		// Queueing is done from the server row. The action button is the host
		// screen's native input anchor, so it is the page's Close button.
		if (UWBP_Sheik_Button_C* B = g_Ui.ActionButton.GetAs<UWBP_Sheik_Button_C>())
		{
			const std::string Sig = std::string("CLOSE") +
				(g_Ui.Focus == Column::Action ? "F" : "");
			if (Sig != g_Ui.ActionSig)
			{
				g_Ui.ActionSig = Sig;
				B->SetLabel(MakeText(L"CLOSE"));
				B->SetWidgetFocus(false, g_Ui.Focus == Column::Action);
			}
		}

		{
			std::string Who = S.LoginDone ? (S.LoginOk ? "Signed in as " + S.User : "Not signed in")
				: "Signing in...";
			if (S.LoginOk && !S.Connected)
				Who += " - reconnecting";
			if (S.TotalPlayers > 0)
				Who += " - " + std::to_string(S.TotalPlayers) + " players online";
			if (!S.Status.empty())
				Who += " - " + S.Status;
			if (S.HaveAccount)
				Who += std::string(" - max ping ") +
					(S.Account.MaxPingMs > 0 ? std::to_string(S.Account.MaxPingMs)
						: std::string("160"));
			if (Who != g_Ui.FooterSig)
			{
				g_Ui.FooterSig = Who;
				if (auto* Sep = g_Ui.Footer.GetAs<UWBP_Sheik_Social_PlayerListSeparator_C>())
					SetTextIf(Sep->CountText, Who);
				if (auto* Sep = g_Ui.Hints.GetAs<UWBP_Sheik_Social_PlayerListSeparator_C>())
					SetTextIf(Sep->CountText,
						"A select/queue  B close  LB/RB show  X mode  View sort  Y preferred  RS hide/show");
				if (auto* Sep = g_Ui.KeyHints.GetAs<UWBP_Sheik_Social_PlayerListSeparator_C>())
					SetTextIf(Sep->CountText,
						"keyboard: arrows move  Enter select/queue  Q/E show  M mode  Tab sort  F preferred  H hide/show");
			}
		}
		{
			std::string Hint;
			if (S.Queue.Active)
				Hint = QueueText(S.Queue);
			else if (E && !g_Ui.PendingJoin && !g_Ui.SelectedServerKey.empty() &&
				g_Ui.SelectedServerKey == E->Key && S.Account.Region == E->Key)
				Hint = "Press Enter/A again to queue.";
			if (Hint != g_Ui.QueueHintSig)
			{
				g_Ui.QueueHintSig = Hint;
				if (auto* Sep = g_Ui.QueueHint.GetAs<UWBP_Sheik_Social_PlayerListSeparator_C>())
				{
					SetTextIf(Sep->CountText, Hint);
					Sep->SetVisibility(Hint.empty() ? ESlateVisibility::Collapsed
						: ESlateVisibility::SelfHitTestInvisible);
				}
			}
		}
		RenderToolbar(A);
	}

	// ---------------------------------------------------------------- page actions

	void FocusList(int Row)
	{
		if (Row < 0 || Row >= (int)g_Ui.RowEntries.size())
			return;
		g_Ui.ListFocus = Row;
		g_Ui.Focus = Column::List;
		if (const SB::Entry* E = FocusedEntry())
			g_Ui.SelectedKey = E->Key;
		g_Ui.NextRender = 0;
	}

	void FocusMode(int Index)
	{
		const SB::Entry* E = FocusedEntry();
		if (!E || Index < 0 || Index >= (int)E->Modes.size())
			return;
		g_Ui.ModeFocus = Index;
		g_Ui.Focus = Column::Modes;
		g_Ui.SelectedMode = E->Modes[Index].Mode;
		g_Ui.NextRender = 0;
	}

	void MatchmakeOn(const SB::Entry& E, const SB::ModeView& M)
	{
		static ULONGLONG s_Last = 0;
		const ULONGLONG Now = GetTickCount64();
		if (Now - s_Last < 300)
			return;
		s_Last = Now;
		const Snapshot S = CopyState();
		if (!S.LoginOk)
		{
			PublishStatus("Matchmaking needs a signed-in account");
			return;
		}
		if (!S.Account.LeaderName.empty())
		{
			PublishStatus("Your party leader " + S.Account.LeaderName + " chooses the server and starts the search");
			return;
		}
		if (E.Hidden)
		{
			PublishStatus(E.Name + " is hidden - turn it on again to play there");
			return;
		}
		const std::string Label = M.Mode + " on " + E.Name;
		RVLog::Line("RVTAB", "matchmake " + Label + " key=" + E.Key + " config=" + M.Config +
			" current=" + S.Account.Region);
		// The first press selects the server and waits for the backend to
		// confirm it. Once it is confirmed, the next press queues with the
		// mode chosen here. The selected server survives leaving the page, so
		// the player can form a party in between.
		const bool AlreadySelected = !g_Ui.SelectedServerKey.empty() &&
			g_Ui.SelectedServerKey == E.Key && S.Account.Region == E.Key;
		if (AlreadySelected)
		{
			g_Ui.SelectedServerConfig = M.Config;
			if (StartMatchmakingWithConfig(M.Config))
			{
				PublishStatus("Starting matchmaking: " + Label);
				g_Ui.NextRender = 0;
				return;
			}
			if (StartNativeMatchmaking(M.Config))
			{
				PublishStatus("Starting matchmaking: " + Label);
				g_Ui.NextRender = 0;
				return;
			}
			PublishStatus("Could not start matchmaking");
			g_Ui.NextRender = 0;
			return;
		}
		// First press: ask the backend to select the server and wait for a
		// fresh region_info that confirms it.
		g_Ui.PendingJoin = true;
		g_Ui.PendingJoinConfig = M.Config;
		g_Ui.PendingJoinLabel = Label;
		g_Ui.PendingJoinRegion = E.Key;
		g_Ui.PendingRegionUntil = Now + 15000;
		g_Ui.PendingJoinEarliest = Now;
		g_Ui.PendingRegionNextPoll = Now + 500;
		g_Ui.PendingJoinSeq = g_RegionInfoSeq.load(std::memory_order_relaxed);
		PublishStatus("Selecting " + E.Name);
		RequestSetRegion(E.Key);
		g_Ui.NextRender = 0;
	}

	void MatchmakeChosen()
	{
		const SB::Entry* E = FocusedEntry();
		if (!E)
		{
			PublishStatus("Choose a server and a mode first");
			return;
		}
		// The action button on a hidden server turns it back on, the same
		// switch the launcher's Servers page has.
		if (E->Hidden)
		{
			if (E->HiddenByPolicy)
			{
				PublishStatus("Community servers are turned off - change COMMUNITY SERVERS above");
				return;
			}
			RequestServerHidden(E->Key, false);
			PublishStatus(E->Name + " is on again - matchmaking can use it");
			g_Ui.NextRender = 0;
			return;
		}
		const SB::ModeView* M = ChosenMode(*E);
		if (!M)
		{
			PublishStatus("Choose a server and a mode first");
			return;
		}
		MatchmakeOn(*E, *M);
	}

	void ToggleFavorite()
	{
		const SB::Entry* E = FocusedEntry();
		if (!E || E->Kind == SB::EntryKind::Auto || E->Kind == SB::EntryKind::Preferred)
			return;
		if (E->Kind == SB::EntryKind::Private)
		{
			PublishStatus("Private servers can't be in the preferred list");
			return;
		}
		if (E->Hidden)
		{
			PublishStatus(E->Name + " is hidden - turn it on first");
			return;
		}
		std::vector<std::string> Order = CopyState().Account.Favorites;
		auto It = std::find(Order.begin(), Order.end(), E->Key);
		if (It != Order.end())
		{
			Order.erase(It);
			PublishStatus(E->Name + " removed from your preferred servers");
		}
		else
		{
			Order.push_back(E->Key);
			PublishStatus(E->Name + " is preferred server #" + std::to_string(Order.size()));
		}
		RequestFavoriteOrder(Order);
		g_Ui.NextRender = 0;
	}

	void ToggleHidden()
	{
		const SB::Entry* E = FocusedEntry();
		if (!E || E->Kind == SB::EntryKind::Auto || E->Kind == SB::EntryKind::Preferred)
			return;
		const Snapshot S = CopyState();
		if (E->Kind == SB::EntryKind::Community && S.Account.OfficialOnly)
		{
			PublishStatus("Community servers are turned off - change COMMUNITY SERVERS first");
			return;
		}
		if (!E->Hidden && E->Kind == SB::EntryKind::Official)
		{
			int Shown = 0;
			for (const SB::Entry& X : g_Ui.Entries)
				if (X.Kind == SB::EntryKind::Official && !X.Hidden)
					++Shown;
			if (Shown <= 1)
			{
				PublishStatus("The last one can't be hidden");
				return;
			}
		}
		RequestServerHidden(E->Key, !E->Hidden);
		PublishStatus(E->Name + (E->Hidden ? " is shown again" : " is hidden - matchmaking won't use it"));
		g_Ui.NextRender = 0;
	}

	void ChangeToolbar(int Slot, int Delta)
	{
		auto Step = [&](int& V, int Count) { V = (V + Delta + Count) % Count; };
		switch (Slot)
		{
		case 0: g_Ui.ShowIndex = g_Ui.ShowIndex == (int)SB::Show::All ? (int)SB::Show::Favorites : (int)SB::Show::All; break;
		case 1: Step(g_Ui.SortIndex, (int)SB::Sort::Count); break;
		case 2: Step(g_Ui.ModeIndex, (int)SB::KnownModes().size() + 1); break;
		case 3:
		{
			break;   // the row is hidden
			int V = CommunityIndex(CopyState().Account);
			Step(V, 3);
			RequestCommunityPolicy(V == 2, V >= 1);
			PublishStatus(std::string("Community servers: ") + kCommunityNames[V]);
			break;
		}
		default: break;
		}
		if (Slot == 2 && g_Ui.ModeIndex > 0)
			g_Ui.SelectedMode = ModeFilter();
		g_Ui.NextRender = 0;
	}

	enum class Act { Up, Down, Left, Right, Accept, Back, ShowPrev, ShowNext, ModeNext, SortNext, Favorite, Hide };

	void DoAction(Act A)
	{
		const SB::Entry* E = FocusedEntry();
		const int Modes = E ? (int)E->Modes.size() : 0;
		switch (A)
		{
		case Act::ShowPrev: ChangeToolbar(0, -1); return;
		case Act::ShowNext: ChangeToolbar(0, 1); return;
		case Act::SortNext: ChangeToolbar(1, 1); return;
		case Act::ModeNext: ChangeToolbar(2, 1); return;
		case Act::Favorite: ToggleFavorite(); return;
		case Act::Hide: ToggleHidden(); return;
		default: break;
		}
		g_Ui.NextRender = 0;
		switch (g_Ui.Focus)
		{
		case Column::Toolbar:
			if (A == Act::Up && g_Ui.ToolbarFocus > 0) --g_Ui.ToolbarFocus;
			else if (A == Act::Down) { if (g_Ui.ToolbarFocus < 3) ++g_Ui.ToolbarFocus; else FocusList(0); }
			else if (A == Act::Left) ChangeToolbar(g_Ui.ToolbarFocus, -1);
			else if (A == Act::Right || A == Act::Accept) ChangeToolbar(g_Ui.ToolbarFocus, 1);
			else if (A == Act::Back) ClosePage();
			break;
		case Column::List:
			if (A == Act::Up) { if (g_Ui.ListFocus > 0) FocusList(g_Ui.ListFocus - 1); else { g_Ui.Focus = Column::Toolbar; g_Ui.ToolbarFocus = 3; } }
			else if (A == Act::Down) FocusList(g_Ui.ListFocus + 1);
			else if (A == Act::Accept && E && E->Hidden) MatchmakeChosen();
			else if ((A == Act::Right || A == Act::Accept) && Modes > 0) FocusMode(g_Ui.ModeFocus);
			else if (A == Act::Back) ClosePage();
			break;
		case Column::Modes:
			if (A == Act::Up) FocusMode((std::max)(g_Ui.ModeFocus - 1, 0));
			else if (A == Act::Down) { if (g_Ui.ModeFocus + 1 < Modes) FocusMode(g_Ui.ModeFocus + 1); else g_Ui.Focus = Column::List; }
			else if (A == Act::Accept && E && g_Ui.ModeFocus < Modes) MatchmakeOn(*E, E->Modes[g_Ui.ModeFocus]);
			else if (A == Act::Left || A == Act::Back) g_Ui.Focus = Column::List;
			break;
		case Column::Action:
			if (A == Act::Up && Modes > 0) FocusMode(Modes - 1);
			else if (A == Act::Accept) ClosePage();
			else if (A == Act::Left || A == Act::Back) g_Ui.Focus = Column::List;
			break;
		}
	}

	// The page's actions, under the game's own key names: the InputCore
	// keyboard names and Slate's synthetic gamepad names.
	bool KeyAction(const std::string& Key)
	{
		if (!g_Ui.Open)
			return false;
		if (Key == "Up" || Key == "Gamepad_DPad_Up" || Key == "Gamepad_LeftStick_Up")
			DoAction(Act::Up);
		else if (Key == "Down" || Key == "Gamepad_DPad_Down" || Key == "Gamepad_LeftStick_Down")
			DoAction(Act::Down);
		else if (Key == "Left" || Key == "Gamepad_DPad_Left" || Key == "Gamepad_LeftStick_Left")
			DoAction(Act::Left);
		else if (Key == "Right" || Key == "Gamepad_DPad_Right" || Key == "Gamepad_LeftStick_Right")
			DoAction(Act::Right);
		else if (Key == "Enter" || Key == "Gamepad_FaceButton_Bottom")
			DoAction(Act::Accept);
		else if (Key == "Gamepad_FaceButton_Right")
			DoAction(Act::Back);
		else if (Key == "Q" || Key == "Gamepad_LeftShoulder")
			DoAction(Act::ShowPrev);
		else if (Key == "E" || Key == "Gamepad_RightShoulder")
			DoAction(Act::ShowNext);
		else if (Key == "M" || Key == "Gamepad_FaceButton_Left")
			DoAction(Act::ModeNext);
		else if (Key == "Tab" || Key == "Gamepad_Special_Left")
			DoAction(Act::SortNext);
		else if (Key == "F" || Key == "Gamepad_FaceButton_Top")
			DoAction(Act::Favorite);
		else if (Key == "H" || Key == "Gamepad_RightThumbstick")
			DoAction(Act::Hide);
		else
			return false;
		return true;
	}

	// The pad fallback for a game without pad key events on this screen. Only
	// the left stick is used once the game itself delivers pad keys.
	void HandleGamepad()
	{
		RV_XInputGetStateFn Fn = GetXInput();
		if (!Fn)
			return;
		RV_XINPUT_STATE State{};
		if (Fn(0, &State) != ERROR_SUCCESS)
			return;
		const WORD Buttons = State.Gamepad.wButtons;
		const WORD Pressed = Buttons & ~g_LastPadButtons;
		g_LastPadButtons = Buttons;

		static int s_StickX = 0, s_StickY = 0;
		const int X = State.Gamepad.sThumbLX;
		const int Y = State.Gamepad.sThumbLY;
		const int NowX = X > 20000 ? 1 : (X < -20000 ? -1 : 0);
		const int NowY = Y > 20000 ? 1 : (Y < -20000 ? -1 : 0);
		const bool StickUp = NowY > 0 && s_StickY <= 0;
		const bool StickDown = NowY < 0 && s_StickY >= 0;
		const bool StickLeft = NowX < 0 && s_StickX >= 0;
		const bool StickRight = NowX > 0 && s_StickX <= 0;
		s_StickX = NowX;
		s_StickY = NowY;

		// A native pad event turns off this source for what it covers: the
		// buttons first, the left stick once the game sends stick keys.
		if (!(g_Ui.NativePadSeen && g_Ui.NativeStickSeen))
		{
			if (StickUp) DoAction(Act::Up);
			if (StickDown) DoAction(Act::Down);
			if (StickLeft) DoAction(Act::Left);
			if (StickRight) DoAction(Act::Right);
		}
		if (!g_Ui.NativePadSeen)
		{
			if ((Pressed & 0x2000) != 0) { DoAction(Act::Back); return; }
			if ((Pressed & 0x0001) != 0) DoAction(Act::Up);
			if ((Pressed & 0x0002) != 0) DoAction(Act::Down);
			if ((Pressed & 0x0004) != 0) DoAction(Act::Left);
			if ((Pressed & 0x0008) != 0) DoAction(Act::Right);
			if ((Pressed & 0x1000) != 0) DoAction(Act::Accept);
			if ((Pressed & 0x0100) != 0) DoAction(Act::ShowPrev);
			if ((Pressed & 0x0200) != 0) DoAction(Act::ShowNext);
			if ((Pressed & 0x4000) != 0) DoAction(Act::ModeNext);
			if ((Pressed & 0x0020) != 0) DoAction(Act::SortNext);
			if ((Pressed & 0x8000) != 0) DoAction(Act::Favorite);
			if ((Pressed & 0x0080) != 0) DoAction(Act::Hide);
		}
	}

	void HandleClick(bool Clicked)
	{
		if (!Clicked || !g_Ui.Open)
			return;
		FLive* Toolbar[] = { &g_Ui.ShowRow, &g_Ui.SortRow, &g_Ui.ModeFilterRow, &g_Ui.CommunityRow };
		for (int Slot = 0; Slot < 4; ++Slot)
			if (UWBP_Sheik_MultiToggle_C* Row = Toolbar[Slot]->GetAs<UWBP_Sheik_MultiToggle_C>())
			{
				if (!IsUnder(Row))
					continue;
				g_Ui.Focus = Column::Toolbar;
				g_Ui.ToolbarFocus = Slot;
				if (Row->ArrowLeftButton && IsUnder(Row->ArrowLeftButton))
					ChangeToolbar(Slot, -1);
				else
					ChangeToolbar(Slot, 1);
				return;
			}
		if (UWBP_Sheik_Button_C* B = g_Ui.ActionButton.GetAs<UWBP_Sheik_Button_C>())
			if (IsUnder(B))
			{
				g_Ui.Focus = Column::Action;
				ClosePage();
				return;
			}
		if (UWidget* List = g_Ui.List.GetAs<UWidget>())
			if (IsUnder(List))
				for (int I = 0; I < (int)g_Ui.ListRows.size() && I < (int)g_Ui.RowEntries.size(); ++I)
					if (UWidget* Row = g_Ui.ListRows[I].GetAs<UWidget>())
						if (IsUnder(Row))
						{
							// A second click on the focused server opens its modes.
							if (g_Ui.Focus == Column::List && I == g_Ui.ListFocus)
								FocusMode(g_Ui.ModeFocus);
							else
								FocusList(I);
							return;
						}
		if (UWidget* Modes = g_Ui.ModeList.GetAs<UWidget>())
			if (IsUnder(Modes))
			{
				const SB::Entry* E = FocusedEntry();
				for (int I = 0; E && I < (int)g_Ui.ModeRows.size() && I < (int)E->Modes.size(); ++I)
					if (UWidget* Row = g_Ui.ModeRows[I].GetAs<UWidget>())
						if (IsUnder(Row))
						{
							// A second click on the focused mode matchmakes.
							if (g_Ui.Focus == Column::Modes && I == g_Ui.ModeFocus)
								MatchmakeOn(*E, E->Modes[I]);
							else
								FocusMode(I);
							return;
						}
			}
	}

	// The player rows run Social panel logic of their own (presence, last
	// seen, name scrolling) that would overwrite the server text. Those calls
	// are dropped for our rows.
	bool IsSuppressedRowCall(UObject* Object, UFunction* Function)
	{
		if (!g_Ui.RowClass || !Object || Object->Class != g_Ui.RowClass)
			return false;
		if (std::find(g_OurRows.begin(), g_OurRows.end(), Object) == g_OurRows.end())
			return false;
		static std::vector<UFunction*> s_Blocked;
		static bool s_Resolved = false;
		if (!s_Resolved)
		{
			s_Resolved = true;
			static const char* const kNames[] = { "Tick", "OnFriendPresenceUpdated", "UpdateStatus",
				"UpdateName", "UpdateLastSeen", "UpdateHeaderText", "UpdateHeaderVisiblity",
				"UpdatePlatformImage", "UpdateBlockedStatus", "UpdateWidgetColor", "SetData",
				"HandleSelect", "OnSelected", "OnSelectedAnimationFinished", "OnGainFocus",
				"OnLoseFocus", "OnInputSourceChanged" };
			for (const char* N : kNames)
				if (UFunction* F = UObject::FindObject<UFunction>(
						std::string("Function WBP_Sheik_Social_PlayerInfo.WBP_Sheik_Social_PlayerInfo_C.") + N))
					s_Blocked.push_back(F);
			RVLog::Line("RVTAB", "row calls blocked: " + std::to_string(s_Blocked.size()));
		}
		return std::find(s_Blocked.begin(), s_Blocked.end(), Function) != s_Blocked.end();
	}

	// Runs once the backend confirms a server switch, or gives up.
	void TickPendingJoin(const Snapshot& S)
	{
		if (!g_Ui.PendingJoin)
			return;
		const ULONGLONG Now = GetTickCount64();
		if (Now >= g_Ui.PendingRegionNextPoll)
		{
			g_Ui.PendingRegionNextPoll = Now + 500;
			QueueCommand("{\"type\":\"get_region\"}");
		}
		const bool Fresh = g_RegionInfoSeq.load(std::memory_order_relaxed) >
			g_Ui.PendingJoinSeq;
		if (Now >= g_Ui.PendingJoinEarliest && Fresh &&
			S.Account.Region == g_Ui.PendingJoinRegion)
		{
			g_Ui.PendingJoin = false;
			// Selecting is separate from queueing: remember the confirmed
			// server and wait for the next press.
			g_Ui.SelectedServerKey = g_Ui.PendingJoinRegion;
			g_Ui.SelectedServerConfig = g_Ui.PendingJoinConfig;
			PublishStatus("Selected " + g_Ui.PendingJoinLabel + ".");
			RVLog::Line("RVTAB", "server selected: " + g_Ui.PendingJoinLabel +
				" key=" + g_Ui.PendingJoinRegion);
		}
		else if (Now > g_Ui.PendingRegionUntil)
		{
			g_Ui.PendingJoin = false;
			PublishStatus("The server switch timed out - try again");
		}
	}

	void ApplyState(const Snapshot& S)
	{
		g_Ui.AppliedVersion = S.Version;
		TickPendingJoin(S);
		g_Ui.NextRender = 0;
	}

	// One-time inventory of the game's own button prompts. The page's legend
	// is plain text today; a native prompt is a ButtonAction widget with one
	// of these data rows, so the glyph follows the player's controller.
	void InspectButtonPrompts()
	{
		static bool s_Done = false;
		if (s_Done)
			return;
		s_Done = true;
		std::vector<UWidget*> Found;
		UObject* Owners[] = { g_Ui.PersistentScreen.Get(), g_Ui.HostScreen.Get() };
		for (UObject* Owner : Owners)
		{
			UUserWidget* W = static_cast<UUserWidget*>(Owner);
			if (W && W->WidgetTree && W->WidgetTree->RootWidget)
				CollectByClass(W->WidgetTree->RootWidget, "WBP_Sheik_ButtonAction_C", Found);
		}
		for (UWidget* W : Found)
		{
			UWBP_Sheik_ButtonAction_C* Action = static_cast<UWBP_Sheik_ButtonAction_C*>(W);
			if (!Action || !IsLiveObject(Action))
				continue;
			std::string Text;
			if (Action->WidgetTree && Action->WidgetTree->RootWidget)
				if (UWidget* T = FindDescendantByName(Action->WidgetTree->RootWidget, "ButtonText"))
					if (T->IsA(UTextBlock::StaticClass()))
						Text = TextToString(static_cast<UTextBlock*>(T)->Text);
			const std::string Row = Action->InputDataRow.RowName.GetName();
			UObject* Table = reinterpret_cast<UObject*>(Action->InputDataRow.DataTable);
			const std::string TableName = Table && IsLiveObject(Table)
				? Table->GetName() : std::string("null");
			RVLog::Line("RVTAB", "prompt row='" + Row + "' table=" + TableName +
				" text='" + Text + "'");
		}
		RVLog::Line("RVTAB", "prompt buttons found: " + std::to_string(Found.size()));
	}

	// The native tab manager owns the tab bar. Adding our name to its list
	// creates a real tab (same class, same slot layout) and leaves every
	// native tab in place. Server goes last.
	void BuildUi()
	{
		if (g_Ui.PageBuilt || g_Ui.PageAttempted)
			return;
		if (!FunctionsReady())
			return;

		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		APlayerController* PC = (GS && World) ? GS->GetPlayerController(World, 0) : nullptr;
		if (!World || !PC)
			return;

		if (!g_Ui.TabCreated)
		{
			UObject* TabsObj = FindVisibleLiveByClass("WBP_Sheik_PersistentMenu_Tabs_C");
			if (!TabsObj)
			{
				static ULONGLONG s_NextLog = 0;
				if (GetTickCount64() >= s_NextLog)
				{
					s_NextLog = GetTickCount64() + 10000;
					RVLog::Line("RVTAB", "persistent tabs not on screen yet");
				}
				return;
			}
			UUserWidget* Tabs = static_cast<UUserWidget*>(TabsObj);
			g_Ui.PersistentTabs.Set(Tabs);
			UWidget* Root = Tabs->WidgetTree ? Tabs->WidgetTree->RootWidget : nullptr;

			UObject* ManagerObj = nullptr;
			if (Root)
				ManagerObj = FindDescendantByClass(Root, "WBP_Sheik_TabManager_Persistent_C");
			if (!ManagerObj)
				ManagerObj = FindLiveByClass("WBP_Sheik_TabManager_Persistent_C");
			if (!ManagerObj)
			{
				RVLog::Line("RVTAB", "tab manager not found");
				return;
			}
			g_Ui.Manager.Set(ManagerObj);

			// The tab bar is the horizontal box whose children are tabs.
			UHorizontalBox* Box = nullptr;
			std::vector<UWidget*> Boxes;
			if (Root)
				CollectByClass(Root, "HorizontalBox", Boxes);
			for (UWidget* Candidate : Boxes)
			{
				if (!Candidate || !Candidate->IsA(UHorizontalBox::StaticClass()))
					continue;
				TArray<UWidget*> Kids = static_cast<UHorizontalBox*>(Candidate)->GetAllChildren();
				if (Kids.Count() == 0)
					continue;
				if (Kids[0] && Kids[0]->Class &&
					Kids[0]->Class->GetName() == "WBP_Sheik_Tab_Persistent_C")
				{
					Box = static_cast<UHorizontalBox*>(Candidate);
					break;
				}
			}
			if (!Box)
			{
				RVLog::Line("RVTAB", "tab box not found");
				return;
			}
			g_Ui.TabBox.Set(Box);

			// A retry must not add a second Server tab.
			TArray<UWidget*> Existing = Box->GetAllChildren();
			for (int32_t I = 0; I < Existing.Count(); ++I)
				if (Existing[I] && TabVisibleLabel(Existing[I]) == kTabLabel)
				{
					g_Ui.OurTab.Set(Existing[I]);
					g_Ui.OurTabIndex = I;
				}
			if (!g_Ui.OurTab.Get())
			{
				// SetTabList's parameter block is two TArrays: TabNames at 0x0
				// and InTabImages at 0x10, so ParmsSize is 0x20. ProcessEvent
				// reads the whole block, and a bare TArray lets the second
				// parameter read adjacent stack memory.
				struct FSetTabListParms
				{
					TArray<FText> TabNames;           // 0x00 (0x10)
					TArray<UTexture2D*> InTabImages;  // 0x10 (0x10)
				};
				static_assert(sizeof(FSetTabListParms) == 0x20,
					"SetTabList takes two 16-byte TArrays");

				FSetTabListParms Parms{};
				for (int32_t I = 0; I < Existing.Count(); ++I)
					Parms.TabNames.Add(MakeText(TabVisibleLabel(Existing[I])));
				Parms.TabNames.Add(MakeText(kTabLabelW));
				// The image list must be the same length as the name list. A
				// null entry is valid and leaves that tab's icon empty.
				for (int32_t I = 0; I < Parms.TabNames.Count(); ++I)
					Parms.InTabImages.Add(nullptr);

				UFunction* Fn = UObject::FindObject<UFunction>(
					"Function WBP_Sheik_TabManager_Persistent.WBP_Sheik_TabManager_Persistent_C.SetTabList");
				if (!Fn)
				{
					RVLog::Line("RVTAB", "SetTabList not found");
					return;
				}
				RVLog::Line("RVTAB", "SetTabList parmsSize=" + std::to_string(Fn->ParmsSize) +
					" names=" + std::to_string(Parms.TabNames.Count()));
				// This build's persistent override reports ParmsSize 0: it takes no
				// reflected parameters, so the last-slot fallback below creates the
				// tab. A build that exposes the two-array block gets the block.
				// Neither path may return here; the fallback is the creation path.
				if (Fn->ParmsSize == 0 || Fn->ParmsSize == sizeof(Parms))
					ManagerObj->ProcessEvent(Fn, &Parms);
				else
					RVLog::Line("RVTAB", "SetTabList has an unexpected parameter size; using the last-slot fallback");
				TArray<UWidget*> After = Box->GetAllChildren();
				for (int32_t I = 0; I < After.Count(); ++I)
					if (After[I] && TabVisibleLabel(After[I]) == kTabLabel)
					{
						g_Ui.OurTab.Set(After[I]);
						g_Ui.OurTabIndex = I;
						break;
					}
				// SetTabList appends, so the last slot is ours even if its
				// label was not readable yet.
				if (!g_Ui.OurTab.Get() && After.Count() > 0)
				{
					g_Ui.OurTab.Set(After[After.Count() - 1]);
					g_Ui.OurTabIndex = After.Count() - 1;
					RVLog::Line("RVTAB", "Server tab taken from the last slot");
				}
				RVLog::Line("RVTAB", "tab list rebuilt, Server index=" +
					std::to_string(g_Ui.OurTabIndex));
			}
			if (!g_Ui.OurTab.GetAs<UUserWidget>())
			{
				RVLog::Line("RVTAB", "Server tab not created");
				return;
			}
			g_Ui.TabCreated = true;
			SetTabLabel(g_Ui.OurTab.GetAs<UUserWidget>(), MakeText(kTabLabelW));
			std::string Order;
			TArray<UWidget*> OrderKids = Box->GetAllChildren();
			for (int32_t I = 0; I < OrderKids.Count(); ++I)
				Order += "[" + std::to_string(I) + "]" + TabVisibleLabel(OrderKids[I]) +
					(I + 1 < OrderKids.Count() ? ", " : "");
			RVLog::Line("RVTAB", "tab order after create=" + Order);
		}

		// The persistent screen owns the tab bar and the top nav. Keep it for
		// the close path and to hide the Battle Pass progress on our page.
		if (!g_Ui.PersistentScreen.Get())
		{
			if (UObject* P = FindVisibleLiveByClass("WBP_Sheik_FrontendPersistentScreen_C"))
			{
				g_Ui.PersistentScreen.Set(P);
				if (UUserWidget* PW = static_cast<UUserWidget*>(P))
					if (PW->WidgetTree && PW->WidgetTree->RootWidget)
						if (UWidget* BP = FindDescendantByClass(PW->WidgetTree->RootWidget,
								"WBP_Sheik_BattlePassProgression_C"))
						{
							g_Ui.TopBattlePass.Set(BP);
							RVLog::Line("RVTAB", "top nav battle pass widget tracked");
						}
			}
		}

		UClass* HostClass = FindClassByName("WBP_Sheik_ScreenJoinRestrictedMatch_C");
		AIGUI_HUDBase* Hud = FindFrontendHud(PC);
		if (!HostClass || !Hud)
		{
			RVLog::Line("RVTAB", "host class or HUD not found");
			return;
		}

		// One host screen per build. Set this before the call so a retry can
		// never create a second page over the first.
		g_Ui.PageAttempted = true;
		UIGUI_ScreenBase* Host = CreateStandaloneHostScreen(HostClass, PC);
		g_Ui.SeparateHost = Host != nullptr;
		if (!Host)
		{
			RVLog::Line("RVTAB", "standalone host failed; using the HUD screen");
			Host = GetOrCreateHudScreen(Hud, HostClass);
		}
		if (!Host)
		{
			RVLog::Line("RVTAB", "host screen not created");
			return;
		}
		g_Ui.HostHud.Set(Hud);

		std::string Source;
		UOverlay* Content = FindHostContent(Host, Source);
		if (!Content && g_Ui.SeparateHost)
		{
			// A standalone screen whose tree did not build is not usable.
			// Hand the game's cached screen back and use it as before.
			RVLog::Line("RVTAB", "standalone host has no content; using the HUD screen");
			Host->RemoveFromViewport();
			Host = GetOrCreateHudScreen(Hud, HostClass);
			g_Ui.SeparateHost = false;
			Source.clear();
			Content = Host ? FindHostContent(Host, Source) : nullptr;
		}
		if (!Host || !Content)
		{
			RVLog::Line("RVTAB", "host content not found");
			return;
		}

		g_Ui.HostScreen.Set(Host);
		g_Ui.HostName = HostClass->GetName();
		Host->SetVisibility(ESlateVisibility::Collapsed);
		// A created screen is not automatically an input receiver. Set the
		// same flags a native screen has before it takes the input focus.
		Host->SetIsEnabled(true);
		Host->SetCanReceiveInputEvents(true);
		Host->SetCanBeNavigatedTo(true);
		Host->SetCanBeNavigatedFrom(true);
		Host->bIsFocusable = true;

		RVLog::Line("RVTAB", "host screen " + Host->GetName() + " content=" +
			Content->GetName() + " source=" + Source +
			" standalone=" + (g_Ui.SeparateHost ? "1" : "0"));
		HideHostContent(Content);

		if (!BuildServerPage(Content))
		{
			RVLog::Line("RVTAB", "server page incomplete");
			return;
		}
		g_Ui.PageBuilt = true;
		RVLog::Line("RVTAB", "server page created");
		InspectButtonPrompts();

		FString Group;
		if (EnsureHostGroup(Host, Group))
		{
			CaptureHostGroupWidgets(Host, Group);
			// Register the page's widgets, but do not focus the hidden screen.
			// Focus is claimed in FocusHostPage when the tab is actually shown.
			RegisterPageInput(true, false);
			g_Ui.NativeInputActive = true;
		}
		RenderBrowser();
		RVLog::Line("RVTAB", "page built");
	}

	std::string LowerAscii(std::string Value)
	{
		for (char& C : Value)
			if (C >= 'A' && C <= 'Z')
				C = (char)(C - 'A' + 'a');
		return Value;
	}

	USheikMatchmakingCallbacks* FindMatchmakingCallbacks()
	{
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		USheikGameInstance* GI = nullptr;
		if (World && World->OwningGameInstance &&
			World->OwningGameInstance->IsA(USheikGameInstance::StaticClass()))
			GI = static_cast<USheikGameInstance*>(World->OwningGameInstance);
		if (!GI)
			return nullptr;
		USheikCallbacksManager* CB = GI->CallbacksManager;
		if (!CB)
		{
			if (UFunction* Fn = UObject::FindObject<UFunction>(
					"Function Sheik.SheikGameInstance.GetCallbacksManager"))
			{
				unsigned char Buf[16] = {};
				GI->ProcessEvent(Fn, Buf);
				CB = *reinterpret_cast<USheikCallbacksManager**>(Buf);
			}
		}
		if (!CB)
			return nullptr;
		if (CB->MatchmakingCallbacks)
			return CB->MatchmakingCallbacks;
		return CB->GetMatchmakingCallbacks();
	}

	// Commits the chosen mode where the Play button reads it. The game's mode
	// card writes these same three fields; the Servers page has to do it as
	// well, because its queue press uses the card's config rather than a card
	// the player opened.
	bool CommitMatchConfig(const std::string& Config)
	{
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		USheikGameInstance* GI = nullptr;
		if (World && World->OwningGameInstance &&
			World->OwningGameInstance->IsA(USheikGameInstance::StaticClass()))
			GI = static_cast<USheikGameInstance*>(World->OwningGameInstance);
		if (!GI)
			return false;
		USheikCallbacksManager* CB = GI->CallbacksManager;
		USheikMatchmakingCallbacks* Mm = CB ? CB->MatchmakingCallbacks : nullptr;
		if (!Mm && CB)
			Mm = CB->GetMatchmakingCallbacks();
		if (!Mm)
			return false;
		const std::wstring W(Config.begin(), Config.end());
		for (int32_t I = 0; I < Mm->MatchmakingConfigs.Count(); ++I)
		{
			const FMatchmakingConfiguration& C = Mm->MatchmakingConfigs[I];
			if (!C.bIsEnabled || !C.ConfigurationName.Data() ||
				wcscmp(C.ConfigurationName.Data(), W.c_str()) != 0)
				continue;
			const int32_t Len = C.ConfigurationName.Count();
			if (!SetEngineFString(&Mm->CurrentMatchConfig, W.c_str(), Len))
				return false;
			SetEngineFString(&GI->CozmoMatchmakingConfig, W.c_str(), Len);
			if (GI->SheikSavedSettings)
				SetEngineFString(&GI->SheikSavedSettings->LastPlayedMatchmakingConfig,
					W.c_str(), Len);
			return true;
		}
		return false;
	}

	// Starts the game's own matchmaking for an explicit config. The Play
	// button's StartMatchmakingForConfig is the in-game path the mode card uses;
	// calling it directly avoids the card's current mode replacing the one the
	// Servers page chose. Falls back to the full Play press when the function is
	// missing or its parameter layout is not a single string.
	bool StartMatchmakingWithConfig(const std::string& Config)
	{
		if (Config.empty())
			return false;
		UObject* Button = FindVisibleLiveByClass("WBP_Sheik_PlayButton_C");
		UFunction* Fn = UObject::FindObject<UFunction>(
			"Function WBP_Sheik_PlayButton.WBP_Sheik_PlayButton_C.StartMatchmakingForConfig");
		if (!Button || !Fn)
		{
			RVLog::Line("RVTAB", std::string("StartMatchmakingForConfig unavailable: ") +
				(!Button ? "no visible Play button" : "function not found"));
			return false;
		}
		const int Size = FunctionParmsSize(Fn);
		const std::vector<FnParam> Params = ReadFunctionParams(Fn);
		static bool s_Logged = false;
		if (!s_Logged)
		{
			s_Logged = true;
			RVLog::Line("RVTAB", "StartMatchmakingForConfig params: " +
				DescribeParams(Params) + " size=" + std::to_string(Size));
		}
		if (Size <= 0 || Size > 0x400)
		{
			RVLog::Line("RVTAB", "StartMatchmakingForConfig unexpected size " +
				std::to_string(Size));
			return false;
		}
		std::vector<unsigned char> Buf(static_cast<size_t>(Size) + 16, 0);
		if (!Params.empty())
		{
			if (Params.size() != 1 ||
				(Params[0].Type != "StrProperty" && Params[0].Type != "StringProperty") ||
				Params[0].Offset < 0 || Params[0].Offset + Params[0].Size > Size)
			{
				RVLog::Line("RVTAB", "StartMatchmakingForConfig layout is not one string");
				return false;
			}
			const std::wstring W(Config.begin(), Config.end());
			if (!SetEngineFString(Buf.data() + Params[0].Offset, W.c_str(),
				static_cast<int32_t>(W.size()) + 1))
			{
				RVLog::Line("RVTAB", "StartMatchmakingForConfig could not write the config");
				return false;
			}
		}
		if (!CommitMatchConfig(Config))
		{
			RVLog::Line("RVTAB", "StartMatchmakingForConfig config not enabled: " + Config);
			return false;
		}
		const ULONGLONG Now = GetTickCount64();
		g_Ui.MatchTraceUntil = Now + 10000;
		g_Ui.MatchCheckAt = Now + 4000;
		g_Ui.MatchCheckConfig = Config;
		g_Ui.MatchStartedSeen = false;
		if (!GuardedCall(Button, Fn, Buf.data()))
		{
			RVLog::Line("RVTAB", "StartMatchmakingForConfig faulted config=" + Config);
			return false;
		}
		RVLog::Line("RVTAB", "started matchmaking for config=" + Config);
		ClosePage();
		return true;
	}

	// Matchmaking starts the way the lobby starts it. The mode is committed
	// where the Play button reads it, the page returns to the Play tab, and
	// once the landing page is up and the party is live, the game's own
	// PlaySelected runs: the same entry as a Play press in the lobby. Its
	// Blueprint runs the party and hotfix steps before the native
	// StartMatchmaking, and the native searching banner shows on the Play
	// screen. A Play pressed while the party is still being repaired after
	// startup fails with NOT FOUND, so the press waits for it.
	bool StartNativeMatchmaking(const std::string& Config)
	{
		USheikMatchmakingCallbacks* MM = FindMatchmakingCallbacks();
		if (!MM)
		{
			RVLog::Line("RVTAB", "matchmaking callbacks not found");
			return false;
		}
		if (MM->bIsInMatchmaking)
		{
			RVLog::Line("RVTAB", "matchmaking already running");
			return true;
		}
		if (!CommitMatchConfig(Config))
		{
			RVLog::Line("RVTAB", "match config not available: " + Config);
			return false;
		}
		g_Ui.PlayPendingConfig = Config;
		g_Ui.PlayPendingUntil = GetTickCount64() + 45000;
		g_Ui.PlayPendingWaitLogged = false;
		RVLog::Line("RVTAB", "play queued config=" + Config);
		ClosePage();
		return true;
	}

	// Runs the queued Play press once the Play screen and the party are ready.
	void TickPendingPlay(ULONGLONG Now)
	{
		if (!g_Ui.PlayPendingUntil)
			return;
		static ULONGLONG s_NextTry = 0;
		if (Now < s_NextTry)
			return;
		s_NextTry = Now + 300;
		if (Now > g_Ui.PlayPendingUntil)
		{
			g_Ui.PlayPendingUntil = 0;
			RVLog::Line("RVTAB", "play gave up waiting for the Play screen");
			PublishStatus("The Play screen did not open - press Matchmake again");
			return;
		}
		UObject* Landing = FindVisibleLiveByClass("WBP_Sheik_ScreenLandingPage_C");
		UObject* Button = FindVisibleLiveByClass("WBP_Sheik_PlayButton_C");
		const bool LandingUp = Landing && static_cast<UUserWidget*>(Landing)->IsVisible();
		const bool ButtonUp = Button && static_cast<UUserWidget*>(Button)->IsVisible();
		if (!LandingUp || !ButtonUp)
		{
			if (!g_Ui.PlayPendingWaitLogged)
			{
				g_Ui.PlayPendingWaitLogged = true;
				RVLog::Line("RVTAB", std::string("play waits: landing=") + (LandingUp ? "1" : "0") +
					" button=" + (ButtonUp ? "1" : "0"));
			}
			return;
		}
		g_Ui.PlayPendingUntil = 0;
		UFunction* Fn = g_PlaySelected;
		if (!Fn)
		{
			RVLog::Line("RVTAB", "PlaySelected not found");
			PublishStatus("Could not start matchmaking");
			return;
		}
		// ParmsSize counts the Blueprint's locals, so the buffer is that size.
		const int Size = FunctionParmsSize(Fn);
		const std::vector<FnParam> Params = ReadFunctionParams(Fn);
		RVLog::Line("RVTAB", "PlaySelected params: " + DescribeParams(Params) +
			"size=" + std::to_string(Size));
		if (Size <= 0 || Size > 0x400 || Params.size() > 1 ||
			(Params.size() == 1 && Params[0].Offset + Params[0].Size > Size) ||
			(Params.size() == 1 && Params[0].Type != "ObjectProperty" && Params[0].Type != "StructProperty"))
		{
			RVLog::Line("RVTAB", "PlaySelected layout unexpected");
			PublishStatus("Could not start matchmaking");
			return;
		}
		// A struct parameter (FInputEventData: binding name, key, user index)
		// stays zero: no key, user 0. Its FKey holds a shared pointer, so a
		// lobby press's bytes are not reused.
		std::vector<unsigned char> Buf((size_t)Size + 16, 0);
		if (Params.size() == 1 && Params[0].Type == "ObjectProperty")
		{
			// The lobby passes the widget that was selected. Use the one a
			// lobby press passed if it is still alive. Otherwise use the Play
			// button itself, which is the widget the persistent screen
			// selects, or else the first widget of the right class inside it.
			UObject* Arg = LastPlaySelectedArg.Get();
			UClass* Want = Params[0].ObjectClass;
			if (Arg && Want && !Arg->IsA(Want))
				Arg = nullptr;
			if (!Arg && Want && Button->IsA(Want))
				Arg = Button;
			if (!Arg && Want && static_cast<UUserWidget*>(Button)->WidgetTree)
				Arg = FindDescendantIsA(static_cast<UUserWidget*>(Button)->WidgetTree->RootWidget, Want);
			*reinterpret_cast<UObject**>(Buf.data() + Params[0].Offset) = Arg;
			RVLog::Line("RVTAB", "PlaySelected arg=" + (Arg ? Arg->GetName() + " (" +
				Arg->Class->GetName() + ")" : std::string("null")));
		}
		g_Ui.MatchTraceUntil = Now + 10000;
		g_Ui.MatchCheckAt = Now + 4000;
		g_Ui.MatchCheckConfig = g_Ui.PlayPendingConfig;
		g_Ui.MatchStartedSeen = false;
		if (!GuardedCall(Button, Fn, Buf.data()))
		{
			RVLog::Line("RVTAB", "PlaySelected faulted config=" + g_Ui.PlayPendingConfig);
			g_Ui.PlayPendingConfig.clear();
			PublishStatus("Could not start matchmaking");
			return;
		}
		RVLog::Line("RVTAB", "play pressed config=" + g_Ui.PlayPendingConfig + " button=" + Button->GetName());
		// The Play press runs the mode resolver synchronously. Once it has run,
		// stop overriding it so the game's own Change Mode works again.
		g_Ui.PlayPendingConfig.clear();
	}

	// For ten seconds after a Matchmake press, each distinct Blueprint call is
	// logged once, so a chain that stops early shows where it stops.
	void TraceMatchDispatch(UObject* Object, UFunction* Function)
	{
		static std::vector<std::string> s_Seen;
		static ULONGLONG s_Window = 0;
		if (s_Window != g_Ui.MatchTraceUntil)
		{
			s_Window = g_Ui.MatchTraceUntil;
			s_Seen.clear();
		}
		if (s_Seen.size() >= 400 || !Object || !Object->Class)
			return;
		const std::string Name = Object->Class->GetName() + "::" + Function->GetName();
		if (Name.find("OnMatchmakingStarted") != std::string::npos)
			g_Ui.MatchStartedSeen = true;
		for (const std::string& Seen : s_Seen)
			if (Seen == Name)
				return;
		s_Seen.push_back(Name);
		RVLog::Line("RVMMTRACE", Name);
	}

}

namespace CommunityTab
{
	// One-time inventory for the server browser design. The asset registry
	// lists every widget under /Game/UI, loaded or not. Each candidate widget
	// is then loaded, created off screen, and its tree written to the log.
	void InspectTree(UWidget* W, int Depth, int& Count)
	{
		if (!W || Count >= 150 || Depth > 10)
			return;
		++Count;
		std::string Line = std::string(Depth * 2, ' ') + W->GetName() + " (" +
			(W->Class ? W->Class->GetName() : "?") + ") vis=" +
			std::to_string((int)W->Visibility);
		if (W->IsA(UTextBlock::StaticClass()))
			Line += " text='" + TextToString(static_cast<UTextBlock*>(W)->GetText()) + "'";
		RVLog::Line("RVINSPECT", Line);
		if (W->IsA(UPanelWidget::StaticClass()))
		{
			TArray<UWidget*> Kids = static_cast<UPanelWidget*>(W)->GetAllChildren();
			for (int32_t I = 0; I < Kids.Count(); ++I)
				InspectTree(Kids[I], Depth + 1, Count);
		}
		else if (W->IsA(UUserWidget::StaticClass()))
		{
			UUserWidget* UW = static_cast<UUserWidget*>(W);
			if (UW->WidgetTree && UW->WidgetTree->RootWidget)
				InspectTree(UW->WidgetTree->RootWidget, Depth + 1, Count);
		}
	}

	// Object path and asset class of every asset under /Game/UI.
	std::vector<std::pair<std::string, std::string>> ListUiAssets()
	{
		std::vector<std::pair<std::string, std::string>> Out;
		UObject* Helpers = UObject::FindObject<UObject>(
			"AssetRegistryHelpers AssetRegistry.Default__AssetRegistryHelpers");
		UFunction* GetFn = UObject::FindObject<UFunction>(
			"Function AssetRegistry.AssetRegistryHelpers.GetAssetRegistry");
		UFunction* ByPathFn = UObject::FindObject<UFunction>(
			"Function AssetRegistry.AssetRegistry.GetAssetsByPath");
		if (!Helpers || !GetFn || !ByPathFn)
		{
			RVLog::Line("RVINSPECT", "asset registry functions not found");
			return Out;
		}
		// GetAssetRegistry returns a TScriptInterface: object, then interface.
		unsigned char Iface[0x10] = {};
		UObject* Registry = nullptr;
		if (GuardedCall(Helpers, GetFn, Iface))
			Registry = *reinterpret_cast<UObject**>(Iface);
		if (!Registry)
		{
			RVLog::Line("RVINSPECT", "asset registry not available");
			return Out;
		}
		UAssetRegistry_GetAssetsByPath_Params P{};
		P.PackagePath = FName("/Game/UI");
		P.bRecursive = true;
		P.bIncludeOnlyOnDiskAssets = false;
		if (P.PackagePath.ComparisonIndex == 0)
		{
			RVLog::Line("RVINSPECT", "/Game/UI is not in the name table");
			return Out;
		}
		if (!GuardedCall(Registry, ByPathFn, &P))
		{
			RVLog::Line("RVINSPECT", "GetAssetsByPath faulted");
			return Out;
		}
		for (int32_t I = 0; I < P.OutAssetData.Count(); ++I)
			Out.emplace_back(P.OutAssetData[I].ObjectPath.GetName(),
				P.OutAssetData[I].AssetClass.GetName());
		return Out;
	}

	void InspectNativeWidgets()
	{
		RVLog::Line("RVINSPECT", "=== widget inventory ===");
		const auto Assets = ListUiAssets();
		int Widgets = 0;
		for (const auto& A : Assets)
			if (A.second.find("Widget") != std::string::npos)
			{
				++Widgets;
				RVLog::Line("RVINSPECT", "asset " + A.first + " class=" + A.second);
			}
		RVLog::Line("RVINSPECT", "assets under /Game/UI=" + std::to_string(Assets.size()) +
			" widgets=" + std::to_string(Widgets));

		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		APlayerController* PC = (GS && World) ? GS->GetPlayerController(World, 0) : nullptr;
		UFunction* CreateFn = UObject::FindObject<UFunction>(
			"Function UMG.WidgetBlueprintLibrary.Create");
		static const char* const kCandidates[] = {
			"WBP_Sheik_Social_PlayerInfo",
			"WBP_Sheik_Social_PlayerListSeparator",
			"WBP_Sheik_Social_TabNew",
			"WBP_Sheik_Settings_DescriptionPanel",
			"WBP_Sheik_Legend",
			"WBP_Sheik_LegendKey",
			"WBP_Sheik_ComboBox",
		};
		for (const char* Name : kCandidates)
		{
			const std::string ClassName = std::string(Name) + "_C";
			std::string Path;
			const std::string Suffix = std::string("/") + Name + "." + Name;
			auto EndsWith = [](const std::string& S, const std::string& End)
			{
				return S.size() > End.size() &&
					S.compare(S.size() - End.size(), End.size(), End) == 0;
			};
			for (const auto& A : Assets)
				if (EndsWith(A.first, Suffix))
					Path = A.first + "_C";
				else if (EndsWith(A.first, Suffix + "_C"))
					Path = A.first;
			UClass* Class = FindClassByName(ClassName.c_str());
			const bool WasLoaded = Class != nullptr;
			if (!Class && !Path.empty())
			{
				const std::wstring WPath(Path.begin(), Path.end());
				Class = LoadClassByPath(WPath.c_str());
			}
			RVLog::Line("RVINSPECT", "--- " + ClassName + " path=" +
				(Path.empty() ? std::string("?") : Path) + " loaded=" +
				(WasLoaded ? "already" : (Class ? "now" : "no")));
			if (!Class || !World || !PC || !CreateFn || !WidgetLib())
				continue;
			UWidgetBlueprintLibrary_Create_Params P{};
			P.WorldContextObject = World;
			P.WidgetType = Class;
			P.OwningPlayer = PC;
			if (!GuardedCall(WidgetLib(), CreateFn, &P) || !P.ReturnValue)
			{
				RVLog::Line("RVINSPECT", "create failed");
				continue;
			}
			int Count = 0;
			InspectTree(P.ReturnValue, 0, Count);
		}

		if (UUserWidget* Host = g_Ui.HostScreen.GetAs<UUserWidget>())
			if (Host->WidgetTree && Host->WidgetTree->RootWidget)
				if (UWidget* Legend = FindDescendantByName(Host->WidgetTree->RootWidget, "Legend"))
				{
					RVLog::Line("RVINSPECT", "--- host Legend");
					int Count = 0;
					InspectTree(Legend, 0, Count);
				}
		RVLog::Line("RVINSPECT", "=== end widget inventory ===");
	}

	void Tick()
	{
		static ULONGLONG NextBuildTry = 0;
		static ULONGLONG NextState = 0;
		static ULONGLONG NextFocusCheck = 0;
		static ULONGLONG NextListProbe = 0;
		static ULONGLONG NextChrome = 0;
		const ULONGLONG Now = GetTickCount64();

		StartBackend();
		g_PageOpenFlag.store(g_Ui.Open);

		TickPendingPlay(Now);

		if (g_Ui.MatchCheckAt && Now >= g_Ui.MatchCheckAt)
		{
			g_Ui.MatchCheckAt = 0;
			USheikMatchmakingCallbacks* MM = FindMatchmakingCallbacks();
			const bool Searching = g_Ui.MatchStartedSeen || (MM && MM->bIsInMatchmaking);
			RVLog::Line("RVTAB", "matchmaking check config=" + g_Ui.MatchCheckConfig +
				" searching=" + (Searching ? "1" : "0") + " startedEvent=" +
				(g_Ui.MatchStartedSeen ? "1" : "0") + " current=" +
				(MM && MM->CurrentMatchConfig.Count() > 1 ? MM->CurrentMatchConfig.ToString() : std::string("-")));
			if (!Searching)
				PublishStatus("Matchmaking did not start");
		}

		// Resolve the tab helpers on a one second budget. They used to be seven unthrottled
		// object table walks on every frontend frame until the persistent menu blueprints
		// loaded. One lookup per second would have taken seven seconds to resolve all seven,
		// and the shortcuts do not work until they are all in hand, so the pass keeps going
		// while it is finding them: these blueprints load together, so the one that just
		// succeeded says the rest are there too. A pass that finds nothing costs one walk.
		static ULONGLONG s_NextTabFn = 0;
		if (Now >= s_NextTabFn)
		{
			s_NextTabFn = Now + 1000;
			// Short circuit: the first one that is still missing ends the pass, so a frontend
			// without these blueprints costs one walk per second, not seven.
			// A held pointer is checked first. Leaving a match reloads the frontend menu blueprints,
			// so these functions come back as NEW objects: the old pointers were freed, every click
			// compared against a dead address, and the Servers tab never opened again after a match.
			// A slot that is no longer live, or now holds a different function, is looked up afresh.
			const auto Need = [](UFunction*& Fn, const char* Name)
			{
				if (Fn)
				{
					const char* Dot = strrchr(Name, '.');
					if (!IsLiveObject(Fn) || !Fn->IsA(UFunction::StaticClass()) ||
						(Dot && Fn->GetName() != Dot + 1))
						Fn = nullptr;
				}
				if (!Fn)
					Fn = UObject::FindObject<UFunction>(Name);
				return Fn != nullptr;
			};
			Need(g_DisplayTabByIndex,
					"Function WBP_Sheik_PersistentMenu_Tabs.WBP_Sheik_PersistentMenu_Tabs_C.DisplayTabByIndex")
				&& Need(g_OnTabSelected,
					"Function WBP_Sheik_PersistentMenu_Tabs.WBP_Sheik_PersistentMenu_Tabs_C.OnTabSelected")
				&& Need(g_OnTabSelectedCb,
					"Function WBP_Sheik_TabManager_Persistent.WBP_Sheik_TabManager_Persistent_C.OnTabSelected_cb")
				&& Need(g_SetSelectedTab,
					"Function WBP_Sheik_TabManager_Persistent.WBP_Sheik_TabManager_Persistent_C.SetSelectedTab")
				&& Need(g_GetSelectedTabIndex,
					"Function WBP_Sheik_TabManager_Persistent.WBP_Sheik_TabManager_Persistent_C.GetSelectedTabIndex")
				&& Need(g_PlaySelected,
					"Function WBP_Sheik_PlayButton.WBP_Sheik_PlayButton_C.PlaySelected")
				&& Need(g_GetSelectedTab,
					"Function WBP_Sheik_TabManager_Persistent.WBP_Sheik_TabManager_Persistent_C.GetSelectedTab");
		}

		if (g_Ui.TabCreated &&
			(!g_Ui.OurTab.GetAs<UUserWidget>() || !g_Ui.PersistentTabs.GetAs<UUserWidget>()))
		{
			RVLog::Line("RVTAB", "frontend widgets gone; rebuilding tab");
			ResetUiState();
		}
		if (g_Ui.PageBuilt && !g_Ui.HostScreen.GetAs<UIGUI_ScreenBase>())
		{
			RVLog::Line("RVTAB", "host screen gone; rebuilding page");
			ResetUiState();
		}

		if ((!g_Ui.TabCreated || !g_Ui.PageBuilt) && Now >= NextBuildTry)
		{
			NextBuildTry = Now + 2000;
			BuildUi();
		}
		if (!g_Ui.TabCreated)
			return;

		if (Now >= g_Ui.NextLabelSet)
		{
			g_Ui.NextLabelSet = Now + 2000;
			if (UUserWidget* Tab = g_Ui.OurTab.GetAs<UUserWidget>())
			{
				static const FText LabelText = MakeText(kTabLabelW);
				SetTabLabel(Tab, LabelText);
			}
		}

		// Fallback selection check: the manager stores the active tab as a
		// direct pointer. If the callbacks cannot identify the tab, this still
		// notices when our tab becomes active.
		{
			static ULONGLONG NextActivePoll = 0;
			if (Now >= NextActivePoll)
			{
				NextActivePoll = Now + 250;
				UObject* Active = ManagerActiveTab();
				if (Active && Active == g_Ui.OurTab.Get() && !g_Ui.Open)
				{
					g_Ui.Open = true;
					g_Ui.PendingShow = true;
					RVLog::Line("RVTAB", "manager active tab is ours");
				}
				int Raw = -1;
				const bool TabSelected = TabIsSelectedRaw(
					g_Ui.OurTab.GetAs<UUserWidget>(), &Raw);
				if (TabSelected)
				{
					g_Ui.PendingHideAt = 0;
					if (!g_Ui.Open)
					{
						g_Ui.Open = true;
						g_Ui.PendingShow = true;
						RVLog::Line("RVTAB", std::string("tab GetIsSelected=1 raw=") +
							std::to_string(Raw));
					}
				}
				else if (g_Ui.Open)
				{
					g_Ui.Open = false;
					g_Ui.PendingHideAt = Now + 100;
					RVLog::Line("RVTAB", std::string("tab GetIsSelected=0 raw=") +
						std::to_string(Raw));
				}
				static ULONGLONG NextTabLog = 0;
				if (Now >= NextTabLog)
				{
					NextTabLog = Now + 2000;
					RVLog::Line("RVTAB", std::string("tab state sel=") +
						(TabSelected ? "1" : "0") + " raw=" + std::to_string(Raw) +
						" open=" + (g_Ui.Open ? "1" : "0"));
				}
			}
		}

		// The tab handler for our index is suppressed in OnProcessEvent. Show
		// the host screen here, outside the ProcessEvent hook.
		if (g_Ui.PendingShow)
		{
			UIGUI_ScreenBase* Host = g_Ui.HostScreen.GetAs<UIGUI_ScreenBase>();
			AIGUI_HUDBase* Hud = g_Ui.HostHud.GetAs<AIGUI_HUDBase>();
			if (g_Ui.PageBuilt && Host && Hud && !g_Ui.HostName.empty())
			{
				const std::string InstName = Host->GetName();
				if (g_Ui.SeparateHost)
				{
					// The HUD's navigation would create or return its cached
					// screen. This host is a private instance, so show it
					// directly and take the focus for it.
					Host->ShowScreen();
					Host->SetVisibility(ESlateVisibility::SelfHitTestInvisible);
					Hud->TransitionFinishedForScreen(Host);
					RVLog::Line("RVTAB", "standalone host shown: " + InstName);
				}
				else
				{
					// IGUI_NavigateToScreen takes the screen asset path. The class
					// name alone is not enough; the native tab screens use
					// /Game/UI/Frontend/Screens/<name>.<name>_C.
					std::string AssetBase = g_Ui.HostName;
					if (AssetBase.size() > 2 &&
						AssetBase.compare(AssetBase.size() - 2, 2, "_C") == 0)
						AssetBase.resize(AssetBase.size() - 2);
					const std::string AssetPath =
						"/Game/UI/Frontend/Screens/" + AssetBase + "." + g_Ui.HostName;
					std::wstring AssetPathW(AssetPath.begin(), AssetPath.end());
					std::wstring HostClassW(g_Ui.HostName.begin(), g_Ui.HostName.end());
					std::wstring InstNameW(InstName.begin(), InstName.end());
					// The HUD map key is not documented. Try the asset path, the
					// class name and the instance name; a wrong one is ignored.
					Hud->IGUI_NavigateToScreen(FString(AssetPathW.c_str()));
					Hud->IGUI_NavigateToScreen(FString(HostClassW.c_str()));
					Hud->IGUI_NavigateToScreen(FString(InstNameW.c_str()));
					// The HUD transition does not guarantee the screen is visible
					// (the host probe showed it stayed collapsed). Show it directly
					// as well, the same call the HUD's ShowScreen core makes.
					Host->ShowScreen();
					Host->SetVisibility(ESlateVisibility::SelfHitTestInvisible);
					// IGUI_NavigateToScreen starts a transition. We show the screen
					// directly so it always draws, but the HUD only makes a screen
					// current, and gives it input, when that transition finishes.
					Hud->TransitionFinishedForScreen(Host);
				}
				{
					UIGUI_ScreenBase* HudScreen = GetHudScreenSafe(Hud);
					RVLog::Line("RVTAB", std::string("hud screen after show=") +
						(HudScreen ? HudScreen->GetName() : std::string("null")) +
						" host=" + InstName);
				}
				FocusHostPage();
				g_Ui.NativeInputActive = true;
				g_Ui.ReassertFocusAt = Now + 500;
				static bool s_InputDump = false;
				if (!s_InputDump)
				{
					s_InputDump = true;
					Hud->IGUI_PrintInputGroups();
					if (!g_Ui.HostGroupName.empty())
						Hud->IGUI_PrintWidgetsInInputGroup(
							FString(g_Ui.HostGroupName.c_str()));
				}
				g_Ui.PendingShow = false;
				RVLog::Line("RVTAB", std::string("host screen shown: ") +
					g_Ui.HostName + " vis=" +
					std::to_string((int)Host->GetVisibility()) + " isVisible=" +
					(Host->IsVisible() ? "1" : "0"));
			}
		}

		if (g_Ui.PendingHideAt && Now >= g_Ui.PendingHideAt)
		{
			g_Ui.PendingHideAt = 0;
			g_Ui.PendingHide = true;
		}
		if (g_Ui.PendingHide)
		{
			g_Ui.PendingHide = false;
			g_Ui.PendingHideAt = 0;
			g_Ui.NativeInputActive = false;
			// Redraw everything on the next open.
			g_Ui.ToolbarSig.clear();
			g_Ui.PanelSig.clear();
			g_Ui.ActionSig.clear();
			g_Ui.FooterSig.clear();
			for (std::string& Sig : g_Ui.ListRowSig) Sig.clear();
			for (std::string& Sig : g_Ui.ModeRowSig) Sig.clear();
			g_Ui.NextRender = 0;
			g_Ui.ReassertFocusAt = 0;
			if (USheikFrontendPersistentScreen* P = g_Ui.PersistentScreen.GetAs<USheikFrontendPersistentScreen>())
				P->EnableTabInput(true, true);
			if (UIGUI_ScreenBase* Host = g_Ui.HostScreen.GetAs<UIGUI_ScreenBase>())
			{
				Host->HideScreen();
				Host->SetVisibility(ESlateVisibility::Collapsed);
				RVLog::Line("RVTAB", "host screen hidden");
				RestoreFrontendFocus("page hidden");
			}
		}

		// The fallback mouse and pad reads are idle while another window is in
		// front. The keyboard and pad keys come from the game's own events.
		const bool Foreground = GameInForeground();
		const bool Down = Foreground && IsMouseDown();
		const bool Clicked = Down && !g_LastMouse;
		g_LastMouse = Down;
		if (!Foreground)
			g_LastPadButtons = 0;

		if (g_Ui.Open)
		{
			{
				static ULONGLONG NextFocusLog = 0;
				if (Now >= NextFocusLog)
				{
					NextFocusLog = Now + 250;
					UIGUI_ScreenBase* Host = g_Ui.HostScreen.GetAs<UIGUI_ScreenBase>();
					UIGUI_WidgetBase* Current = Host ? Host->GetCurrentFocusedWidget(0) : nullptr;
					static std::string s_LastFocus;
					const std::string Name = Current ? Current->GetName() : std::string("null");
					if (Name != s_LastFocus)
					{
						s_LastFocus = Name;
						RVLog::Line("RVTAB", "native focus -> " + Name);
					}
				}
			}

			if (Now >= NextFocusCheck)
			{
				NextFocusCheck = Now + 1000;
				for (FLive& L : g_Ui.HostHidden)
					if (UWidget* W = L.GetAs<UWidget>())
						if (W->IsVisible())
							W->SetVisibility(ESlateVisibility::Collapsed);
				if (UWidget* TopBp = g_Ui.TopBattlePass.GetAs<UWidget>())
					if (TopBp->IsVisible())
						TopBp->SetVisibility(ESlateVisibility::Collapsed);
			}

			if (g_Ui.ReassertFocusAt && Now >= g_Ui.ReassertFocusAt)
			{
				g_Ui.ReassertFocusAt = 0;
				// The screen transition can move the keyboard focus after the
				// show path has run. Set it once more so the page answers the
				// first key press without a click.
				if (UIGUI_ScreenBase* Host = g_Ui.HostScreen.GetAs<UIGUI_ScreenBase>())
				{
					Host->SetKeyboardFocus();
					RVLog::Line("RVTAB", "keyboard focus set after show");
				}
			}

			// Escape opens the frontend's options menu above this page. It owns
			// the keyboard while it is up, and closing it can leave the focus on
			// the frontend. Take it back for the page once the menu is gone.
			{
				static ULONGLONG s_NextOpenFocus = 0;
				if (Now >= s_NextOpenFocus)
				{
					s_NextOpenFocus = Now + 500;
					if (UIGUI_ScreenBase* Host = g_Ui.HostScreen.GetAs<UIGUI_ScreenBase>())
						if (Host->IsVisible() && !Host->HasKeyboardFocus() &&
							!SettingsScreenVisible())
							Host->SetKeyboardFocus();
				}
			}

			if (Foreground)
			{
				if (Clicked)
				{
					static int s_ClickLogs = 0;
					if (s_ClickLogs < 20)
					{
						++s_ClickLogs;
						UWorld* W = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
						FVector2D VP{}, PL{};
						if (W && LayoutLib())
						{
							VP = LayoutLib()->GetMousePositionOnViewport(W);
							PL = LayoutLib()->GetMousePositionOnPlatform();
						}
						RVLog::Line("RVTAB", "mouse click vp=" + std::to_string((int)VP.X) + "," +
							std::to_string((int)VP.Y) + " plat=" + std::to_string((int)PL.X) + "," +
							std::to_string((int)PL.Y) + " list=" +
							(IsUnder(g_Ui.List.GetAs<UWidget>()) ? "1" : "0") + " modes=" +
							(IsUnder(g_Ui.ModeList.GetAs<UWidget>()) ? "1" : "0"));
					}
				}
				HandleClick(Clicked);
				HandleGamepad();
			}
			// Countdowns and match clocks tick once a second; input renders
			// at once.
			if (Now >= g_Ui.NextRender)
			{
				g_Ui.NextRender = Now + 1000;
				RenderBrowser();
			}
		}
		else if (Now >= NextChrome)
		{
			NextChrome = Now + 2000;
			if (UWidget* TopBp = g_Ui.TopBattlePass.GetAs<UWidget>())
				if (!TopBp->IsVisible())
					TopBp->SetVisibility(ESlateVisibility::Visible);
		}

		if (Now >= NextState)
		{
			NextState = Now + 1000;
			Snapshot S = CopyState();
			if (S.Version != g_Ui.AppliedVersion)
				ApplyState(S);
		}

		if (g_Ui.PageBuilt && Now >= NextListProbe)
		{
			NextListProbe = Now + 5000;
			UIGUI_ScreenBase* Host = g_Ui.HostScreen.GetAs<UIGUI_ScreenBase>();
			UIGUI_WidgetBase* Current = Host ? Host->GetCurrentFocusedWidget(0) : nullptr;
			RVLog::Line("RVTAB", std::string("host probe open=") +
				(g_Ui.Open ? "1" : "0") + " rows=" +
				std::to_string(g_Ui.ListRows.size()) + " group=" +
				std::string(g_Ui.HostGroupName.begin(), g_Ui.HostGroupName.end()) +
				" focus=" + (Current ? Current->GetName() : std::string("null")) +
				" hostVis=" + (Host ? std::to_string((int)Host->GetVisibility()) : std::string("null")) +
				" hostIsVisible=" + (Host && Host->IsVisible() ? "1" : "0") +
				" displayFn=" + (g_DisplayTabByIndex ? g_DisplayTabByIndex->GetName() : std::string("null")));
		}
	}

	// The page owns the keyboard while it is open. Slate hands each key press
	// to the host screen and to the persistent frontend; the first delivery
	// runs the page action and every delivery is stopped before the blueprint
	// sees it. Nothing is read from the OS, so keys pressed in another window
	// never reach the page, and the host's own form and legend cannot be
	// shown by its key handlers.
	bool NativeKeyEvent(UObject* Object, UFunction* Function, void* Parms)
	{
		if (!Function)
			return false;
		const bool IsHost = Object == g_Ui.HostScreen.Get();
		const bool IsPersistent = Object == g_Ui.PersistentScreen.Get();
		const bool IsAction = Object == g_Ui.ActionButton.Get();
		const bool IsList = Object == g_Ui.List.Get();
		if (!IsHost && !IsPersistent && !IsAction && !IsList)
			return false;
		// A key that closes the page is still delivered to the other screen.
		// Keep consuming the rest of that press after the page has closed.
		static ULONGLONG s_PressUntil = 0;
		const ULONGLONG Now = GetTickCount64();
		const bool PressInFlight = Now <= s_PressUntil;
		if (!g_Ui.Open && !PressInFlight)
			return false;
		const std::string Name = Function->GetName();
		// Only these events matter here. Every other event on these screens (and the persistent
		// screen gets many each frame) is left alone, so it is let through before anything else
		// is asked - the options menu check below used to run for all of them.
		const bool IsKey = Name == "OnPreviewKeyDown" || Name == "OnKeyDown" ||
			Name == "OnKeyChar" || Name == "OnKeyUp";
		if (!IsKey && Name != "OnInputSourceChanged")
			return false;
		// The options menu is a normal frontend screen and owns the keyboard
		// while it is up. The page waits behind it.
		if (g_Ui.Open && SettingsScreenVisible())
			return false;
		// The frontend updates its button prompts when the input device
		// changes. The page draws its own prompts, so that update is stopped
		// while the page is open.
		if (Name == "OnInputSourceChanged")
			return true;
		if ((Name == "OnPreviewKeyDown" || Name == "OnKeyDown") && g_Ui.Open)
		{
			FName Key;
			bool Repeat = false;
			if (!NativeKeyName(Function, Parms, Key, Repeat))
			{
				static bool s_Logged = false;
				if (!s_Logged)
				{
					s_Logged = true;
					RVLog::Line("RVTAB", "native key event could not be read");
				}
			}
			else if (!Repeat)
			{
				const std::string KeyName = Key.GetName();
				// Escape opens the frontend's options menu on every tab, this
				// one included. Leave that press to the game.
				if (KeyName == "Escape")
					return false;
				// One press reaches more than one of these screens. The page
				// acts on the first delivery only.
				static std::string s_LastKey;
				static ULONGLONG s_LastAt = 0;
				const bool Duplicate = KeyName == s_LastKey && Now - s_LastAt < 25;
				s_LastKey = KeyName;
				s_LastAt = Now;
				if (!Duplicate)
				{
					s_PressUntil = Now + 50;
					// One line per key name: enough to confirm the native
					// path and to see the pad's key names.
					static std::vector<std::string> s_Seen;
					if (s_Seen.size() < 40 &&
						std::find(s_Seen.begin(), s_Seen.end(), KeyName) == s_Seen.end())
					{
						s_Seen.push_back(KeyName);
						RVLog::Line("RVTAB", std::string("native key ") + KeyName +
							" via " + Name + " on " + Object->GetName());
					}
					if (KeyName.compare(0, 8, "Gamepad_") == 0)
					{
						if (!g_Ui.NativePadSeen)
							RVLog::Line("RVTAB", "gamepad key events arrive: " + KeyName);
						g_Ui.NativePadSeen = true;
						if (KeyName.find("Gamepad_LeftStick_") == 0)
							g_Ui.NativeStickSeen = true;
					}
					KeyAction(KeyName);
				}
			}
		}
		return true;
	}

	bool OnProcessEvent(UObject* Object, UFunction* Function, void* Parms)
	{
		if (!Function)
			return false;
		if (IsSuppressedRowCall(Object, Function))
			return true;
		if (NativeKeyEvent(Object, Function, Parms))
			return true;
		// The Play button's mode resolver must not replace the mode the Servers
		// page chose. Its FString out parameter is at offset 0.
		{
			static UFunction* s_GetUpdatedConfig = nullptr;
			static ULONGLONG s_NextResolve = 0;
			const ULONGLONG Now = GetTickCount64();
			if (!s_GetUpdatedConfig && Now >= s_NextResolve)
			{
				s_NextResolve = Now + 1000;
				s_GetUpdatedConfig = UObject::FindObject<UFunction>(
					"Function Sheik.SheikMatchmakingCallbacks.GetUpdatedCurrentMatchConfig");
			}
			if (s_GetUpdatedConfig && Function == s_GetUpdatedConfig && Parms &&
				!g_Ui.PlayPendingConfig.empty())
			{
				const std::wstring W(g_Ui.PlayPendingConfig.begin(),
					g_Ui.PlayPendingConfig.end());
				if (SetEngineFString(Parms, W.c_str(), static_cast<int32_t>(W.size()) + 1))
				{
					RVLog::Line("RVTAB", "forced GetUpdatedCurrentMatchConfig -> " +
						g_Ui.PlayPendingConfig);
					return true;
				}
			}
		}
		if (g_Ui.MatchTraceUntil && GetTickCount64() < g_Ui.MatchTraceUntil)
			TraceMatchDispatch(Object, Function);
		if (Function == g_PlaySelected && g_PlaySelected && Parms)
		{
			const std::vector<FnParam> Params = ReadFunctionParams(Function);
			if (Params.size() == 1 && Params[0].Type == "ObjectProperty")
			{
				UObject* Arg = *reinterpret_cast<UObject**>(
					reinterpret_cast<char*>(Parms) + Params[0].Offset);
				if (Arg && IsLiveObject(Arg))
				{
					LastPlaySelectedArg.Set(Arg);
					RVLog::Line("RVTAB", "PlaySelected called with " + Arg->GetName() +
						" (" + Arg->Class->GetName() + ")");
				}
				else
					RVLog::Line("RVTAB", "PlaySelected called with null");
			}
		}
		{
			static UFunction* s_Nav = UObject::FindObject<UFunction>(
				"Function IGUserInterface.IGUI_HUDBase.IGUI_NavigateToScreen");
			static UFunction* s_Show = UObject::FindObject<UFunction>(
				"Function IGUserInterface.IGUI_HUDBase.IGUI_ShowScreen");
			static UFunction* s_Focus = UObject::FindObject<UFunction>(
				"Function IGUserInterface.IGUI_ScreenBase.SetFocusOnScreen");
			if (Function == s_Nav || Function == s_Show)
			{
				std::string Param;
				if (const FString* ScreenName = reinterpret_cast<const FString*>(Parms))
					Param = ScreenName->IsValid() ? ScreenName->ToString() : std::string();
				RVLog::Line("RVTAB", std::string("hud ") + Function->GetName() +
					" name=" + Param + " obj=" +
					(Object ? Object->GetName() : std::string("?")));
			}
			else if (Function == s_Focus)
				RVLog::Line("RVTAB", "SetFocusOnScreen on " +
					(Object ? Object->GetName() : std::string("?")));
		}
		// Bring-up diagnostic: show the tab selection path. Capped so it
		// cannot turn the ProcessEvent hot path into a log flood.
		{
			static int s_Logged = 0;
			const bool Interesting = Object &&
				(Object == g_Ui.PersistentTabs.Get() || Object == g_Ui.Manager.Get() ||
				 Object == g_Ui.OurTab.Get());
			if (Interesting && s_Logged < 300)
			{
				const std::string Fn = Function->GetName();
				if (Fn.find("Tab") != std::string::npos ||
					Fn.find("Display") != std::string::npos ||
					Fn.find("Select") != std::string::npos ||
					Fn.find("Navigate") != std::string::npos ||
					Fn.find("Screen") != std::string::npos)
				{
					++s_Logged;
					RVLog::Line("RVTAB", std::string("dispatch ") +
						(Object->Class ? Object->Class->GetName() : "?") + "::" + Fn);
				}
			}
		}
		if (Function == g_OnTabSelectedCb && Object == g_Ui.Manager.Get() &&
			g_Ui.OurTabIndex >= 0)
		{
			static bool s_CbParms = false;
			if (!s_CbParms)
			{
				s_CbParms = true;
				RVLog::Line("RVTAB", "OnTabSelected_cb parmsSize=" +
					std::to_string(Function->ParmsSize));
			}
			UObject* Manager = g_Ui.Manager.Get();
			UIGUI_WidgetBase* Source = nullptr;
			int32_t Index = -1;
			if (Parms && Function->ParmsSize >= 0x0C)
			{
				Source = *reinterpret_cast<UIGUI_WidgetBase**>(Parms);
				Index = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(Parms) + 8);
			}
			if (Index < 0 && Manager && g_GetSelectedTabIndex &&
				g_GetSelectedTabIndex->ParmsSize >= 4)
			{
				int32_t Queried = -1;
				Manager->ProcessEvent(g_GetSelectedTabIndex, &Queried);
				Index = Queried;
			}
			UIGUI_WidgetBase* Selected = nullptr;
			if (Manager && g_GetSelectedTab && g_GetSelectedTab->ParmsSize >= 8)
				Manager->ProcessEvent(g_GetSelectedTab, &Selected);
			UObject* Active = ManagerActiveTab();
			int TabsOff = -1, MgrOff = -1;
			UObject* TabsSel = FindTabPointer(g_Ui.PersistentTabs.Get(), 0x260, 0x600, &TabsOff);
			UObject* MgrSel = FindTabPointer(Manager, 0x400, 0x520, &MgrOff);
			const bool Ours = (Index == g_Ui.OurTabIndex) ||
				(Selected && reinterpret_cast<UObject*>(Selected) == g_Ui.OurTab.Get()) ||
				(Active && Active == g_Ui.OurTab.Get()) ||
				(Source && reinterpret_cast<UObject*>(Source) == g_Ui.OurTab.Get()) ||
				(TabsSel && TabsSel == g_Ui.OurTab.Get()) ||
				(MgrSel && MgrSel == g_Ui.OurTab.Get()) ||
				TabIsSelectedRaw(g_Ui.OurTab.GetAs<UUserWidget>());
			RVLog::Line("RVTAB", std::string("manager OnTabSelected_cb ours=") +
				(Ours ? "1" : "0") + " tabsSel=" +
				(TabsSel ? TabsSel->GetName() : std::string("null")) + "@" +
				std::to_string(TabsOff) + " mgrSel=" +
				(MgrSel ? MgrSel->GetName() : std::string("null")) + "@" +
				std::to_string(MgrOff));
			if (Ours)
			{
				g_Ui.PendingShow = true;
				g_Ui.Open = true;
				g_Ui.PendingHideAt = 0;
				// Let the tab's own selection and visual state run. Only the
				// DisplayTabByIndex screen switch is suppressed below.
				return false;
			}
			g_Ui.Open = false;
			g_Ui.PendingHideAt = GetTickCount64() + 100;
			return false;
		}
		if (Function == g_SetSelectedTab && Object == g_Ui.Manager.Get() &&
			g_Ui.OurTabIndex >= 0)
		{
			static bool s_SetParms = false;
			if (!s_SetParms)
			{
				s_SetParms = true;
				RVLog::Line("RVTAB", "SetSelectedTab parmsSize=" +
					std::to_string(Function->ParmsSize));
			}
			UIGUI_WidgetBase* Source = Parms && Function->ParmsSize >= 8
				? *reinterpret_cast<UIGUI_WidgetBase**>(Parms) : nullptr;
			if (Source && reinterpret_cast<UObject*>(Source) == g_Ui.OurTab.Get())
			{
				g_Ui.Open = true;
				g_Ui.PendingShow = true;
				RVLog::Line("RVTAB", "SetSelectedTab source is our tab");
			}
			return false;
		}
		if (Function == g_OnTabSelected && Object == g_Ui.PersistentTabs.Get() &&
			g_Ui.OurTabIndex >= 0)
		{
			static bool s_ParmsLogged = false;
			if (!s_ParmsLogged)
			{
				s_ParmsLogged = true;
				RVLog::Line("RVTAB", "OnTabSelected parmsSize=" +
					std::to_string(Function->ParmsSize));
			}
			int32_t Index = -1;
			UIGUI_WidgetBase* Source = nullptr;
			if (Parms && Function->ParmsSize >= 0x0C)
			{
				Source = *reinterpret_cast<UIGUI_WidgetBase**>(Parms);
				Index = *reinterpret_cast<int32_t*>(reinterpret_cast<char*>(Parms) + 8);
			}
			UObject* Manager = g_Ui.Manager.Get();
			if (Index < 0 && Manager && g_GetSelectedTabIndex &&
				g_GetSelectedTabIndex->ParmsSize >= 4)
			{
				int32_t Queried = -1;
				Manager->ProcessEvent(g_GetSelectedTabIndex, &Queried);
				Index = Queried;
			}
			UIGUI_WidgetBase* Selected = nullptr;
			if (Manager && g_GetSelectedTab && g_GetSelectedTab->ParmsSize >= 8)
				Manager->ProcessEvent(g_GetSelectedTab, &Selected);
			UObject* Active = ManagerActiveTab();
			int TabsOff = -1, MgrOff = -1;
			UObject* TabsSel = FindTabPointer(g_Ui.PersistentTabs.Get(), 0x260, 0x600, &TabsOff);
			UObject* MgrSel = FindTabPointer(Manager, 0x400, 0x520, &MgrOff);
			const bool Ours = (Index == g_Ui.OurTabIndex) ||
				(Selected && reinterpret_cast<UObject*>(Selected) == g_Ui.OurTab.Get()) ||
				(Active && Active == g_Ui.OurTab.Get()) ||
				(Source && reinterpret_cast<UObject*>(Source) == g_Ui.OurTab.Get()) ||
				(TabsSel && TabsSel == g_Ui.OurTab.Get()) ||
				(MgrSel && MgrSel == g_Ui.OurTab.Get()) ||
				TabIsSelectedRaw(g_Ui.OurTab.GetAs<UUserWidget>());
			RVLog::Line("RVTAB", std::string("tabs OnTabSelected ours=") +
				(Ours ? "1" : "0") + " tabsSel=" +
				(TabsSel ? TabsSel->GetName() : std::string("null")) + "@" +
				std::to_string(TabsOff) + " mgrSel=" +
				(MgrSel ? MgrSel->GetName() : std::string("null")) + "@" +
				std::to_string(MgrOff));
			if (Ours)
			{
				g_Ui.PendingShow = true;
				g_Ui.Open = true;
				g_Ui.PendingHideAt = 0;
				// Let the tab's own selection and visual state run. Only the
				// DisplayTabByIndex screen switch is suppressed below.
				return false;
			}
			g_Ui.Open = false;
			g_Ui.PendingHideAt = GetTickCount64() + 100;
			return false;
		}
		if (Function != g_DisplayTabByIndex)
			return false;
		if (Object != g_Ui.PersistentTabs.Get())
			return false;
		if (g_Ui.OurTabIndex < 0)
			return false;
		const int32_t Index = Parms ? *reinterpret_cast<int32_t*>(Parms) : -1;
		if (Index == g_Ui.OurTabIndex)
		{
			g_Ui.PendingShow = true;
			g_Ui.Open = true;
			RVLog::Line("RVTAB", "native tab " + std::to_string(Index) +
				" redirected to host screen");
			return true;
		}
		g_Ui.Open = false;
		g_Ui.PendingHideAt = GetTickCount64() + 100;
		return false;
	}

	// The Settings > Game row reads and writes the account's matchmaking ping
	// ceiling. 0 means the backend default (160 ms).
	int GetMaxPingMs()
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		return g_State.Account.MaxPingMs;
	}

	bool GetJoinInProgress()
	{
		std::lock_guard<std::mutex> Lock(g_StateMx);
		return g_State.Account.JoinInProgress;
	}

	void SetJoinInProgressPref(bool On)
	{
		SetJoinInProgress(On);
	}

	void SetMaxPingMs(int Ms)
	{
		SetMaxPing(Ms);
	}
}

namespace CommunityTab
{
	void SetGameIpv6(bool On)
	{
		int Expected = 0;
		if (On) g_GameIpv6.compare_exchange_strong(Expected, 1);   // never re-enables after a failure
	}
	bool GameIpv6()
	{
		return GameSupportsIPv6();
	}
	void NoteIpv6JoinFailed()
	{
		g_GameIpv6.store(-1);
	}
	std::string PrimaryEndpointFor(const std::string& Ip, int Port)
	{
		std::string Want = Ip;
		if (Want.size() > 2 && Want.front() == '[' && Want.back() == ']') Want = Want.substr(1, Want.size() - 2);
		auto Lower = [](std::string S) { for (char& C : S) C = (char)tolower((unsigned char)C); return S; };
		Want = Lower(Want);
		std::lock_guard<std::mutex> Lock(g_StateMx);
		for (const UiServer& S : g_State.Servers)
			for (const ServerBrowserModel::Endpoint& E : S.Endpoints)
				if (E.Port == Port && Lower(E.Ip) == Want && !S.Ip.empty() && S.Port > 0)
					return S.Ip + ":" + std::to_string(S.Port);
		return std::string();
	}
	// In a match the peer can disappear from the list. Keep its last route until the list says otherwise.
	bool IsAnycastIp(const std::string& Ip)
	{
		static std::vector<std::string> s_Known;
		std::lock_guard<std::mutex> Lock(g_StateMx);
		const auto Known = std::find(s_Known.begin(), s_Known.end(), Ip);
		bool Listed = false;
		for (const UiServer& S : g_State.Servers)
		{
			if (S.Ip != Ip) continue;
			Listed = true;
			if (!S.Anycast) continue;
			if (Known == s_Known.end() && s_Known.size() < 64) s_Known.push_back(Ip);
			return true;
		}
		if (Known == s_Known.end()) return false;
		if (!Listed) return true;
		s_Known.erase(Known);
		return false;
	}
}
