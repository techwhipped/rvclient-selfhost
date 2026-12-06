// ServerProbe.h - one ping probe shared by the Servers tab and the HUD readout.
//
// ICMP is the primary measurement. A game-port UDP handshake is only used when
// ICMP gets no answer at all, because its time depends on the server's frame.
// Both take the median of several samples instead of the minimum: one lucky
// packet would otherwise set the number.
#pragma once

#include <string>

namespace RV
{
	namespace ServerProbe
	{
		struct Result
		{
			int Ms = -1;
			std::string Method;
		};

		// ICMP echo. Returns the median of the answered samples, -1 if none.
		int Icmp(const std::string& Ip, int Samples = 5, int GapMs = 230, int TimeoutMs = 800);

		// The game's own 29 byte connect handshake to one server port. Returns
		// the median of the answered samples, -1 if none. IPv4 or IPv6.
		int Udp(const std::string& Ip, int Port, int Samples = 5, int GapMs = 230, int TimeoutMs = 800);

		// ICMP first; UDP to Port only when ICMP got no answer at all.
		Result Endpoint(const std::string& Ip, int Port, int Samples = 5, int GapMs = 230, int TimeoutMs = 800);

		// true when this PC has a working global IPv6 address (2000::/3, not Teredo/6to4).
		bool HasGlobalIpv6();
	}
}
