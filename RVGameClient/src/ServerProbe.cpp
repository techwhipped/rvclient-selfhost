// ServerProbe.cpp - the shared ICMP and game-port UDP probes.
//
// The Servers tab measures every advertised server endpoint every 15 seconds,
// and the HUD readout measures the server it is playing on every 3 seconds.
// Both use these functions so the two readings mean the same thing.
#include "pch.h"
#include "ServerProbe.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <ipexport.h>
#include <icmpapi.h>
#include <iphlpapi.h>

#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ws2_32.lib")

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

namespace RV
{
	namespace ServerProbe
	{
		namespace
		{
			std::string Unbracket(const std::string& Ip)
			{
				if (Ip.size() >= 2 && Ip.front() == '[' && Ip.back() == ']')
					return Ip.substr(1, Ip.size() - 2);
				return Ip;
			}

			// The median of the samples that answered. An empty list is -1.
			int Median(std::vector<int>& Values)
			{
				if (Values.empty())
					return -1;
				std::sort(Values.begin(), Values.end());
				return Values[Values.size() / 2];
			}

			int Icmp4Once(const std::string& Host, int TimeoutMs)
			{
				IN_ADDR Addr{};
				if (InetPtonA(AF_INET, Host.c_str(), &Addr) != 1)
					return -1;
				HANDLE Icmp = IcmpCreateFile();
				if (Icmp == INVALID_HANDLE_VALUE)
					return -1;
				char Send[32] = {};
				DWORD ReplySize = sizeof(ICMP_ECHO_REPLY) + sizeof(Send) + 8;
				std::vector<char> Reply(ReplySize);
				const DWORD Count = IcmpSendEcho(Icmp, Addr.s_addr, Send, sizeof(Send), nullptr,
					Reply.data(), ReplySize, (DWORD)TimeoutMs);
				int Ms = -1;
				if (Count > 0)
				{
					auto* R = reinterpret_cast<const ICMP_ECHO_REPLY*>(Reply.data());
					if (R->Status == IP_SUCCESS && R->RoundTripTime <= 5000)
						Ms = (int)R->RoundTripTime;
				}
				IcmpCloseHandle(Icmp);
				return Ms;
			}

			int Icmp6Once(const std::string& Host, int TimeoutMs)
			{
				sockaddr_in6 Dest{};
				Dest.sin6_family = AF_INET6;
				if (InetPtonA(AF_INET6, Host.c_str(), &Dest.sin6_addr) != 1)
					return -1;
				HANDLE Icmp = Icmp6CreateFile();
				if (Icmp == INVALID_HANDLE_VALUE)
					return -1;
				sockaddr_in6 Source{};
				Source.sin6_family = AF_INET6;
				char Send[32] = {};
				DWORD ReplySize = sizeof(ICMPV6_ECHO_REPLY) + sizeof(Send) + 8;
				std::vector<char> Reply(ReplySize);
				const DWORD Count = Icmp6SendEcho2(Icmp, nullptr, nullptr, nullptr, &Source, &Dest,
					Send, sizeof(Send), nullptr, Reply.data(), ReplySize, (DWORD)TimeoutMs);
				int Ms = -1;
				if (Count > 0)
				{
					auto* R = reinterpret_cast<const ICMPV6_ECHO_REPLY*>(Reply.data());
					if (R->Status == IP_SUCCESS && R->RoundTripTime <= 5000)
						Ms = (int)R->RoundTripTime;
				}
				IcmpCloseHandle(Icmp);
				return Ms;
			}

			int IcmpOnce(const std::string& Host, int TimeoutMs)
			{
				return Host.find(':') != std::string::npos
					? Icmp6Once(Host, TimeoutMs) : Icmp4Once(Host, TimeoutMs);
			}
		}

		int Icmp(const std::string& Ip, int Samples, int GapMs, int TimeoutMs)
		{
			const std::string Host = Unbracket(Ip);
			if (Host.empty() || Samples < 1)
				return -1;
			std::vector<int> Answered;
			for (int I = 0; I < Samples; ++I)
			{
				if (I)
					Sleep((DWORD)GapMs);
				const int Ms = IcmpOnce(Host, TimeoutMs);
				if (Ms >= 0)
					Answered.push_back(Ms);
			}
			return Median(Answered);
		}

		int Udp(const std::string& Ip, int Port, int Samples, int GapMs, int TimeoutMs)
		{
			const std::string Host = Unbracket(Ip);
			if (Port <= 0 || Samples < 1)
				return -1;
			// IPv4 or IPv6 (2026-11-23): the IPv6 answer proves the game port itself is reachable over IPv6,
			// which an ICMPv6 echo does not (and many firewalls drop ICMPv6 anyway).
			sockaddr_storage Dest{};
			int DestLen = 0;
			const bool V6 = Host.find(':') != std::string::npos;
			if (V6)
			{
				sockaddr_in6* D = reinterpret_cast<sockaddr_in6*>(&Dest);
				if (InetPtonA(AF_INET6, Host.c_str(), &D->sin6_addr) != 1)
					return -1;
				D->sin6_family = AF_INET6;
				D->sin6_port = htons((u_short)Port);
				DestLen = sizeof(sockaddr_in6);
			}
			else
			{
				sockaddr_in* D = reinterpret_cast<sockaddr_in*>(&Dest);
				if (InetPtonA(AF_INET, Host.c_str(), &D->sin_addr) != 1)
					return -1;
				D->sin_family = AF_INET;
				D->sin_port = htons((u_short)Port);
				DestLen = sizeof(sockaddr_in);
			}

			SOCKET S = socket(V6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (S == INVALID_SOCKET)
				return -1;
			setsockopt(S, SOL_SOCKET, SO_RCVTIMEO,
				reinterpret_cast<const char*>(&TimeoutMs), sizeof(TimeoutMs));

			// The first packet of the game's connect handshake. The server's
			// net driver answers it with a challenge and keeps no state.
			unsigned char Packet[29] = {};
			Packet[0] = 0x01;
			Packet[28] = 0x08;

			std::vector<int> Answered;
			for (int I = 0; I < Samples; ++I)
			{
				if (I)
					Sleep((DWORD)GapMs);
				const auto Start = std::chrono::steady_clock::now();
				const int Sent = sendto(S, reinterpret_cast<const char*>(Packet), sizeof(Packet), 0,
					reinterpret_cast<const sockaddr*>(&Dest), DestLen);
				if (Sent != (int)sizeof(Packet))
					break;
				unsigned char Reply[64] = {};
				sockaddr_storage From{};
				int FromSize = sizeof(From);
				const int Count = recvfrom(S, reinterpret_cast<char*>(Reply), sizeof(Reply), 0,
					reinterpret_cast<sockaddr*>(&From), &FromSize);
				const bool SameHost = V6
					? (From.ss_family == AF_INET6 && memcmp(&reinterpret_cast<sockaddr_in6*>(&From)->sin6_addr,
						&reinterpret_cast<sockaddr_in6*>(&Dest)->sin6_addr, sizeof(IN6_ADDR)) == 0)
					: (From.ss_family == AF_INET && reinterpret_cast<sockaddr_in*>(&From)->sin_addr.s_addr ==
						reinterpret_cast<sockaddr_in*>(&Dest)->sin_addr.s_addr);
				if (Count >= 1 && (Reply[0] & 1) && SameHost)
				{
					const auto Elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - Start).count();
					int Ms = (int)Elapsed;
					if (Ms < 1)
						Ms = 1;
					Answered.push_back(Ms);
				}
			}
			closesocket(S);
			return Median(Answered);
		}

		Result Endpoint(const std::string& Ip, int Port, int Samples, int GapMs, int TimeoutMs)
		{
			Result Out;
			// An IPv6 endpoint counts only when the game port answers over IPv6: matchmaking sends a player to the
			// IPv6 address only with a number for it, so an ICMPv6 echo through a firewall that still blocks the
			// game port must not produce one.
			if (Unbracket(Ip).find(':') != std::string::npos)
			{
				Out.Ms = Udp(Ip, Port, Samples, GapMs, TimeoutMs);
				if (Out.Ms >= 0)
					Out.Method = "udp";
				return Out;
			}
			Out.Ms = Icmp(Ip, Samples, GapMs, TimeoutMs);
			if (Out.Ms >= 0)
			{
				Out.Method = "icmp";
				return Out;
			}
			Out.Ms = Udp(Ip, Port, Samples, GapMs, TimeoutMs);
			if (Out.Ms >= 0)
				Out.Method = "udp";
			return Out;
		}

		bool HasGlobalIpv6()
		{
			ULONG Size = 16 * 1024;
			std::vector<unsigned char> Buf(Size);
			const ULONG Flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
			ULONG R = GetAdaptersAddresses(AF_INET6, Flags, nullptr,
				reinterpret_cast<IP_ADAPTER_ADDRESSES*>(Buf.data()), &Size);
			if (R == ERROR_BUFFER_OVERFLOW)
			{
				Buf.resize(Size);
				R = GetAdaptersAddresses(AF_INET6, Flags, nullptr,
					reinterpret_cast<IP_ADAPTER_ADDRESSES*>(Buf.data()), &Size);
			}
			if (R != NO_ERROR)
				return false;
			for (auto* A = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(Buf.data()); A; A = A->Next)
			{
				if (A->OperStatus != IfOperStatusUp || A->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
					continue;
				for (auto* U = A->FirstUnicastAddress; U; U = U->Next)
				{
					const sockaddr* Sa = U->Address.lpSockaddr;
					if (!Sa || Sa->sa_family != AF_INET6)
						continue;
					const unsigned char* B = reinterpret_cast<const sockaddr_in6*>(Sa)->sin6_addr.u.Byte;
					if ((B[0] & 0xE0) != 0x20)                 // global unicast is 2000::/3 only
						continue;
					if (B[0] == 0x20 && B[1] == 0x01 && B[2] == 0 && B[3] == 0)
						continue;                              // Teredo tunnel: no good for game traffic
					if (B[0] == 0x20 && B[1] == 0x02)
						continue;                              // 6to4 relay
					return true;
				}
			}
			return false;
		}
	}
}
