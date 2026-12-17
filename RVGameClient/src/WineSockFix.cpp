// WineSockFix.cpp - voice chat's network under Wine/Proton.
//
// ODIN (the voice SDK, odin.dll) joins its room over QUIC/UDP. Under Wine the room closed
// ~0.15 s after "joining" with "OS Error 10045" (WSAEOPNOTSUPP, Linux laptop 2026-10-13), every
// retry, so a Linux player never joined voice. QUIC's Windows UDP layer passes extra control
// data with each packet (ECN bits, packet info) and turns on the socket options for it; Wine
// does not support all of that.
//
// Only under Wine: the Winsock calls are wrapped so that
//   - every failure is logged (first few per call) - the log names the call that breaks;
//   - WSASendMsg / WSARecvMsg that fail with "not supported" while carrying control data are
//     retried without it, and from then on sent without it (ECN is optional for QUIC);
//   - IP-level socket options Wine rejects (ECN / packet info / don't-fragment) report success,
//     so the QUIC layer keeps going without them. UDP-level options (send/receive coalescing)
//     are left failing - pretending those work would make QUIC send oversized packets.
#include "pch.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include <atomic>
#include <mutex>
#include <set>
#include <map>
#include <vector>
#include <string>
#include "MinHook.h"
#include <winhttp.h>
#include <windns.h>
#pragma comment(lib, "dnsapi.lib")   // DnsRecordListFree (host override)
#include "Logger.h"
#include "StatsOverlay.h"

#pragma comment(lib, "Ws2_32.lib")

namespace
{
    std::atomic<bool> gStripControl{ false };

    void WLog(const std::string& m) { RVLog::Line("VOICE", "[winsock] " + m); }

    // Each different failure (call + code + error) is logged once - a call that fails at every
    // voice rejoin can't flood the log, and a new kind of failure always shows up.
    bool Allow(std::atomic<int>&, const std::string& sig)
    {
        static std::mutex m;
        static std::set<std::string> seen;
        std::lock_guard<std::mutex> hold(m);
        return seen.size() < 200 && seen.insert(sig).second;
    }

    using WSASendMsg_t = int (WSAAPI*)(SOCKET, LPWSAMSG, DWORD, LPDWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
    using WSAIoctl_t = int (WSAAPI*)(SOCKET, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
    using setsockopt_t = int (WSAAPI*)(SOCKET, int, int, const char*, int);
    using getsockopt_t = int (WSAAPI*)(SOCKET, int, int, char*, int*);

    WSASendMsg_t  oSendMsg = nullptr;
    WSAIoctl_t    oIoctl = nullptr;
    setsockopt_t  oSetOpt = nullptr;
    getsockopt_t  oGetOpt = nullptr;
    LPFN_WSARECVMSG gRealRecvMsg = nullptr;

    std::atomic<int> nSend{ 0 }, nRecv{ 0 }, nIoctl{ 0 }, nSet{ 0 }, nGet{ 0 };

    std::string CmsgTypes(const WSAMSG* m)
    {
        std::string out;
        if (!m || !m->Control.buf || m->Control.len < sizeof(WSACMSGHDR)) return "none";
        for (WSACMSGHDR* c = WSA_CMSG_FIRSTHDR(m); c; c = WSA_CMSG_NXTHDR(m, c))
            out += std::to_string(c->cmsg_level) + "/" + std::to_string(c->cmsg_type) + " ";
        return out.empty() ? "none" : out;
    }

    int WSAAPI HkSendMsg(SOCKET s, LPWSAMSG msg, DWORD flags, LPDWORD sent, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr)
    {
        if (gStripControl.load() && msg && msg->Control.len > 0)
        {
            WSAMSG copy = *msg;
            copy.Control.buf = nullptr; copy.Control.len = 0;
            return oSendMsg(s, &copy, flags, sent, ov, cr);
        }
        const int r = oSendMsg(s, msg, flags, sent, ov, cr);
        if (r == SOCKET_ERROR)
        {
            const int e = WSAGetLastError();
            if (e == WSA_IO_PENDING || e == WSAEWOULDBLOCK) { WSASetLastError(e); return r; }
            if (Allow(nSend, "send" + std::to_string(e))) WLog("WSASendMsg failed " + std::to_string(e) + " (control: " + CmsgTypes(msg) + ")");
            if (msg && msg->Control.len > 0 && (e == WSAEOPNOTSUPP || e == WSAEINVAL || e == WSAENOPROTOOPT))
            {
                gStripControl = true;
                WLog("sending without control data from now on (Wine)");
                WSAMSG copy = *msg;
                copy.Control.buf = nullptr; copy.Control.len = 0;
                return oSendMsg(s, &copy, flags, sent, ov, cr);
            }
            WSASetLastError(e);
        }
        return r;
    }

    int WSAAPI HkRecvMsg(SOCKET s, LPWSAMSG msg, LPDWORD got, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr)
    {
        if (gStripControl.load() && msg && msg->Control.len > 0)
        {
            const ULONG keep = msg->Control.len;
            msg->Control.len = 0;
            const int r = gRealRecvMsg(s, msg, got, ov, cr);
            if (r == SOCKET_ERROR && WSAGetLastError() == WSA_IO_PENDING) msg->Control.len = keep;   // filled later
            return r;
        }
        const int r = gRealRecvMsg(s, msg, got, ov, cr);
        if (r == SOCKET_ERROR)
        {
            const int e = WSAGetLastError();
            if (e == WSA_IO_PENDING || e == WSAEWOULDBLOCK || e == WSAEMSGSIZE) { WSASetLastError(e); return r; }
            if (Allow(nRecv, "recv" + std::to_string(e))) WLog("WSARecvMsg failed " + std::to_string(e));
            if (msg && msg->Control.len > 0 && (e == WSAEOPNOTSUPP || e == WSAEINVAL || e == WSAENOPROTOOPT))
            {
                gStripControl = true;
                WLog("receiving without control data from now on (Wine)");
                msg->Control.len = 0;
                return gRealRecvMsg(s, msg, got, ov, cr);
            }
            WSASetLastError(e);
        }
        return r;
    }

    int WSAAPI HkIoctl(SOCKET s, DWORD code, LPVOID in, DWORD inLen, LPVOID out, DWORD outLen, LPDWORD ret, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr)
    {
        const int r = oIoctl(s, code, in, inLen, out, outLen, ret, ov, cr);
        if (r == SOCKET_ERROR)
        {
            const int e = WSAGetLastError();
            if (e == WSA_IO_PENDING || e == WSAEWOULDBLOCK) { WSASetLastError(e); return r; }
            char hex[16]; sprintf_s(hex, "%08lX", code);
            // A control that only SETS a mode (no output wanted) and that Wine doesn't know, e.g.
            // "ignore ICMP resets" on UDP: report it as done - QUIC treats these as optional.
            // Controls that return data are left failing (made-up output would be worse).
            const bool settingOnly = (out == nullptr || outLen == 0) && code != SIO_GET_EXTENSION_FUNCTION_POINTER;
            const bool fake = settingOnly && e == WSAEOPNOTSUPP;
            if (Allow(nIoctl, "ioctl" + std::string(hex) + "/" + std::to_string(e)))
                WLog("WSAIoctl 0x" + std::string(hex) + " failed " + std::to_string(e) + (fake ? " - reported as done" : ""));
            if (fake) { if (ret) *ret = 0; return 0; }
            WSASetLastError(e);
            return r;
        }
        // Hand out our WSARecvMsg wrapper (QUIC looks the function up this way).
        static const GUID kRecvMsg = WSAID_WSARECVMSG;
        if (code == SIO_GET_EXTENSION_FUNCTION_POINTER && in && inLen == sizeof(GUID) &&
            out && outLen >= sizeof(LPFN_WSARECVMSG) && memcmp(in, &kRecvMsg, sizeof(GUID)) == 0)
        {
            auto real = *(LPFN_WSARECVMSG*)out;
            if (real && real != (LPFN_WSARECVMSG)HkRecvMsg)
            {
                gRealRecvMsg = real;
                *(LPFN_WSARECVMSG*)out = HkRecvMsg;
            }
        }
        return r;
    }

    // IPV6_V6ONLY as set on each socket: Wine can't READ it back (getsockopt level 41 option 27
    // -> 10045, the laptop log 2026-10-13) and ODIN closed its room on that error.
    std::mutex gV6Mx;
    std::map<SOCKET, DWORD> gV6Only;

    int WSAAPI HkSetOpt(SOCKET s, int level, int name, const char* val, int len)
    {
        if (level == IPPROTO_IPV6 && name == IPV6_V6ONLY && val && len >= (int)sizeof(DWORD))
        {
            std::lock_guard<std::mutex> hold(gV6Mx);
            if (gV6Only.size() > 4096) gV6Only.clear();
            gV6Only[s] = *(const DWORD*)val ? 1 : 0;
        }
        const int r = oSetOpt(s, level, name, val, len);
        if (r == SOCKET_ERROR)
        {
            const int e = WSAGetLastError();
            const bool ipLevel = level == IPPROTO_IP || level == IPPROTO_IPV6;
            if (Allow(nSet, "set" + std::to_string(level) + "/" + std::to_string(name) + "/" + std::to_string(e)))
                WLog("setsockopt level " + std::to_string(level) + " option " + std::to_string(name) +
                     " failed " + std::to_string(e) + (ipLevel ? " - reported as done" : ""));
            if (ipLevel && (e == WSAEOPNOTSUPP || e == WSAENOPROTOOPT || e == WSAEINVAL)) return 0;
            WSASetLastError(e);
        }
        return r;
    }

    int WSAAPI HkGetOpt(SOCKET s, int level, int name, char* val, int* len)
    {
        const int r = oGetOpt(s, level, name, val, len);
        if (r == SOCKET_ERROR)
        {
            const int e = WSAGetLastError();
            // "Is this IPv6 socket IPv6-only?" - answer with what was set on it, else the Windows
            // (and Wine) default for a new IPv6 socket: yes.
            if (level == IPPROTO_IPV6 && name == IPV6_V6ONLY && val && len && *len > 0)
            {
                DWORD v = 1;
                {
                    std::lock_guard<std::mutex> hold(gV6Mx);
                    auto it = gV6Only.find(s);
                    if (it != gV6Only.end()) v = it->second;
                }
                // Any buffer size the caller gave (BOOL / int / byte): little-endian v, zero-padded.
                const int n = *len < (int)sizeof(DWORD) ? *len : (int)sizeof(DWORD);
                const int given = *len;
                memset(val, 0, (size_t)*len);
                memcpy(val, &v, (size_t)n);
                *len = n;
                if (Allow(nGet, "v6only-answered"))
                    WLog("getsockopt IPV6_V6ONLY not supported by Wine (" + std::to_string(e) + ") - answered " +
                         std::to_string(v) + " (buffer " + std::to_string(given) + " bytes)");
                return 0;
            }
            if (Allow(nGet, "getdetail" + std::to_string(level) + "/" + std::to_string(name)))
                WLog("getsockopt detail: val=" + std::string(val ? "set" : "null") + " len=" +
                     (len ? std::to_string(*len) : std::string("null")));
            if (Allow(nGet, "get" + std::to_string(level) + "/" + std::to_string(name) + "/" + std::to_string(e)))
                WLog("getsockopt level " + std::to_string(level) + " option " + std::to_string(name) + " failed " + std::to_string(e));
            WSASetLastError(e);
        }
        return r;
    }

    // Log-only: other calls that could be the one failing (no behaviour change).
    using sendto_t = int (WSAAPI*)(SOCKET, const char*, int, int, const sockaddr*, int);
    using WSASendTo_t = int (WSAAPI*)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const sockaddr*, int, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
    using ioctlsocket_t = int (WSAAPI*)(SOCKET, long, u_long*);
    using bind_t = int (WSAAPI*)(SOCKET, const sockaddr*, int);
    sendto_t oSendTo = nullptr; WSASendTo_t oWSASendTo = nullptr; ioctlsocket_t oIoctlSocket = nullptr; bind_t oBind = nullptr;

    int LogFail(int r, const char* what, long extra = 0)
    {
        if (r != SOCKET_ERROR) return r;
        const int e = WSAGetLastError();
        if (e != WSAEWOULDBLOCK && e != WSA_IO_PENDING &&
            Allow(nGet, std::string(what) + std::to_string(extra) + "/" + std::to_string(e)))
            WLog(std::string(what) + (extra ? " " + std::to_string(extra) : "") + " failed " + std::to_string(e));
        WSASetLastError(e);
        return r;
    }
    // These two also feed the ping probe (StatsOverlay::NotePacket): a function carries one hook, and
    // under Wine this one usually gets there first.
    int WSAAPI HkSendTo(SOCKET s, const char* b, int n, int f, const sockaddr* to, int tl)
    {
        StatsOverlay::NotePacket(s, to);
        return LogFail(oSendTo(s, b, n, f, to, tl), "sendto");
    }
    int WSAAPI HkWSASendTo(SOCKET s, LPWSABUF b, DWORD c, LPDWORD sent, DWORD f, const sockaddr* to, int tl, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr)
    { StatsOverlay::NotePacket(s, to); return LogFail(oWSASendTo(s, b, c, sent, f, to, tl, ov, cr), "WSASendTo"); }
    int WSAAPI HkIoctlSocket(SOCKET s, long cmd, u_long* arg) { return LogFail(oIoctlSocket(s, cmd, arg), "ioctlsocket", cmd); }
    int WSAAPI HkBind(SOCKET s, const sockaddr* a, int l) { return LogFail(oBind(s, a, l), "bind", a ? a->sa_family : 0); }

    template <typename T>
    void Hook(const char* fn, LPVOID detour, T* original)
    {
        // Only these hooks are enabled - never MH_ALL_HOOKS, which would also switch on hooks
        // other code created but keeps disabled on purpose.
        LPVOID target = nullptr;
        MH_STATUS st = MH_CreateHookApiEx(L"ws2_32", fn, detour, (LPVOID*)original, &target);
        if (st == MH_OK) st = MH_EnableHook(target);
        if (st != MH_OK) WLog(std::string("handler ") + fn + " failed (" + std::to_string((int)st) + ")");
    }
}

// ---- host override (Linux launcher) ----------------------------------------------------------
// A router whose DNS hands out a stale address for the backend's host name (AT&T gateway 2026-10-13: a
// parking server) left the game unable to sign in, and the launcher's fallback - the backend's
// direct address - didn't load the challenges (repdata.json). The Linux launcher looks the name
// up itself over encrypted DNS and passes RVCLIENT_HOST_OVERRIDE="<host>=<address>";
// the game's own lookups of that name then return that address, so it stays on a proxy (TLS
// still checks the real name). Unset - Windows, play.sh - nothing changes.
namespace
{
    // port: "" = unchanged; otherwise (e.g. "8443") the game's HTTPS connections to this host go to that port
    // (a relay's second port, for a network or antivirus that intercepts 443 - two players, 2026-12-16).
    struct HostPin { std::string host; std::string ip; std::string port; };
    std::vector<HostPin> gPins;

    const HostPin* PinFor(const char* name)
    {
        if (!name) return nullptr;
        for (const auto& p : gPins) if (_stricmp(p.host.c_str(), name) == 0) return &p;
        return nullptr;
    }
    const HostPin* PinForW(const wchar_t* name)
    {
        if (!name) return nullptr;
        char buf[256]; int n = WideCharToMultiByte(CP_UTF8, 0, name, -1, buf, sizeof(buf), nullptr, nullptr);
        return n > 0 ? PinFor(buf) : nullptr;
    }

    using getaddrinfo_t = int (WSAAPI*)(PCSTR, PCSTR, const ADDRINFOA*, PADDRINFOA*);
    using GetAddrInfoW_t = int (WSAAPI*)(PCWSTR, PCWSTR, const ADDRINFOW*, PADDRINFOW*);
    using GetAddrInfoExW_t = int (WSAAPI*)(PCWSTR, PCWSTR, DWORD, LPGUID, const ADDRINFOEXW*, PADDRINFOEXW*,
                                           timeval*, LPOVERLAPPED, LPLOOKUPSERVICE_COMPLETION_ROUTINE, LPHANDLE);
    getaddrinfo_t oGai = nullptr; GetAddrInfoW_t oGaiW = nullptr; GetAddrInfoExW_t oGaiExW = nullptr;
    std::atomic<int> nPin{ 0 };

    void PinLog(const HostPin& p)
    {
        if (nPin.fetch_add(1) < 3)
            WLog("lookup of " + p.host + " -> " + p.ip + (p.port.empty() ? "" : " port " + p.port) + " (from the launcher)");
    }
    // A lookup that names the HTTPS port (a socket library passes it as the service) moves to the pin's port.
    bool IsHttpsSvc(const char* svc) { return svc && (strcmp(svc, "443") == 0 || _stricmp(svc, "https") == 0); }
    bool IsHttpsSvcW(const wchar_t* svc) { return svc && (wcscmp(svc, L"443") == 0 || _wcsicmp(svc, L"https") == 0); }
    int WSAAPI HkGai(PCSTR node, PCSTR svc, const ADDRINFOA* hints, PADDRINFOA* res)
    {
        if (const HostPin* p = PinFor(node))
        {
            PinLog(*p);
            return oGai(p->ip.c_str(), !p->port.empty() && IsHttpsSvc(svc) ? p->port.c_str() : svc, hints, res);
        }
        return oGai(node, svc, hints, res);
    }
    int WSAAPI HkGaiW(PCWSTR node, PCWSTR svc, const ADDRINFOW* hints, PADDRINFOW* res)
    {
        if (const HostPin* p = PinForW(node))
        {
            PinLog(*p);
            const std::wstring ip(p->ip.begin(), p->ip.end()), port(p->port.begin(), p->port.end());
            return oGaiW(ip.c_str(), !port.empty() && IsHttpsSvcW(svc) ? port.c_str() : svc, hints, res);
        }
        return oGaiW(node, svc, hints, res);
    }
    int WSAAPI HkGaiExW(PCWSTR node, PCWSTR svc, DWORD ns, LPGUID id, const ADDRINFOEXW* hints, PADDRINFOEXW* res,
                        timeval* tv, LPOVERLAPPED ov, LPLOOKUPSERVICE_COMPLETION_ROUTINE cr, LPHANDLE h)
    {
        if (const HostPin* p = PinForW(node))
        {
            PinLog(*p);
            const std::wstring ip(p->ip.begin(), p->ip.end()), port(p->port.begin(), p->port.end());
            return oGaiExW(ip.c_str(), !port.empty() && IsHttpsSvcW(svc) ? port.c_str() : svc, ns, id, hints, res, tv, ov, cr, h);
        }
        return oGaiExW(node, svc, ns, id, hints, res, tv, ov, cr, h);
    }
    // Windows' WinHTTP (the game's REST calls) looks names up with DnsQueryEx, not getaddrinfo (a test 2026-12-16:
    // the getaddrinfo pins above never saw a WinHTTP lookup). For a pinned name: the IPv4 query is answered with a
    // record Windows itself made (its own answer for "localhost") carrying the pinned address, so WinHTTP frees it
    // as usual; the IPv6 query gets "no records". IPv4 pins only.
    using DnsQueryEx_t = DNS_STATUS (WINAPI*)(PDNS_QUERY_REQUEST, PDNS_QUERY_RESULT, PDNS_QUERY_CANCEL);
    DnsQueryEx_t oDqx = nullptr;
    DNS_STATUS WINAPI HkDqx(PDNS_QUERY_REQUEST req, PDNS_QUERY_RESULT res, PDNS_QUERY_CANCEL cancel)
    {
        const HostPin* p = req && res ? PinForW(req->QueryName) : nullptr;
        in_addr a4{};
        if (p && inet_pton(AF_INET, p->ip.c_str(), &a4) == 1)
        {
            if (req->QueryType == DNS_TYPE_AAAA)
            {
                res->QueryStatus = DNS_INFO_NO_RECORDS;
                res->pQueryRecords = nullptr;
                return DNS_INFO_NO_RECORDS;
            }
            if (req->QueryType == DNS_TYPE_A)
            {
                DNS_QUERY_REQUEST q{};
                q.Version = DNS_QUERY_REQUEST_VERSION1;
                q.QueryName = L"localhost";
                q.QueryType = DNS_TYPE_A;
                q.QueryOptions = DNS_QUERY_STANDARD;
                DNS_QUERY_RESULT tmp{};
                tmp.Version = DNS_QUERY_REQUEST_VERSION1;
                if (oDqx(&q, &tmp, nullptr) == ERROR_SUCCESS && tmp.pQueryRecords)
                {
                    int n = 0;
                    for (PDNS_RECORD r = tmp.pQueryRecords; r; r = r->pNext)
                        if (r->wType == DNS_TYPE_A) { r->Data.A.IpAddress = a4.S_un.S_addr; ++n; }
                    if (n > 0)
                    {
                        PinLog(*p);
                        res->QueryStatus = ERROR_SUCCESS;
                        res->QueryOptions = tmp.QueryOptions;
                        res->pQueryRecords = tmp.pQueryRecords;
                        return ERROR_SUCCESS;
                    }
                    DnsRecordListFree(tmp.pQueryRecords, DnsFreeRecordList);
                }
                // No record to reuse: the normal lookup.
            }
        }
        return oDqx(req, res, cancel);
    }
    // WinHTTP (the game's REST calls) takes the port in WinHttpConnect, not in the lookup.
    using WinHttpConnect_t = HINTERNET (WINAPI*)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
    WinHttpConnect_t oWhc = nullptr;
    std::atomic<int> nPort{ 0 };
    HINTERNET WINAPI HkWhc(HINTERNET session, LPCWSTR server, INTERNET_PORT port, DWORD reserved)
    {
        if (const HostPin* p = PinForW(server))
            if (!p->port.empty() && (port == INTERNET_DEFAULT_HTTPS_PORT || port == INTERNET_DEFAULT_PORT))
            {
                const INTERNET_PORT alt = (INTERNET_PORT)atoi(p->port.c_str());
                if (alt > 0)
                {
                    if (nPort.fetch_add(1) < 3) WLog("connect to " + p->host + " on port " + p->port + " (from the launcher)");
                    return oWhc(session, server, alt, reserved);
                }
            }
        return oWhc(session, server, port, reserved);
    }
}

namespace WineSockFix
{
    void InstallHostOverride()
    {
        static std::atomic<bool> done{ false };
        if (done.exchange(true)) return;
        char buf[512] = {};
        const DWORD n = GetEnvironmentVariableA("RVCLIENT_HOST_OVERRIDE", buf, sizeof(buf));
        if (n == 0 || n >= sizeof(buf)) return;
        // "host=ip;host=ip" - only literal IPv4/IPv6 addresses are taken.
        std::string all(buf);
        size_t at = 0;
        while (at < all.size())
        {
            size_t end = all.find(';', at); if (end == std::string::npos) end = all.size();
            const std::string item = all.substr(at, end - at);
            const size_t eq = item.find('=');
            if (eq != std::string::npos && eq > 0)
            {
                HostPin pin{ item.substr(0, eq), item.substr(eq + 1), "" };
                // "ip:port" (IPv4 only - an IPv6 address has colons of its own).
                const size_t colon = pin.ip.find(':');
                if (colon != std::string::npos && pin.ip.find(':', colon + 1) == std::string::npos)
                {
                    pin.port = pin.ip.substr(colon + 1);
                    pin.ip = pin.ip.substr(0, colon);
                    const int pn = atoi(pin.port.c_str());
                    if (pn <= 0 || pn > 65535) pin.port.clear();
                }
                in_addr a4{}; in6_addr a6{};
                if (inet_pton(AF_INET, pin.ip.c_str(), &a4) == 1 || inet_pton(AF_INET6, pin.ip.c_str(), &a6) == 1)
                    gPins.push_back(pin);
            }
            at = end + 1;
        }
        if (gPins.empty()) return;
        MH_Initialize();   // already done at start-up normally; harmless again
        LoadLibraryW(L"ws2_32.dll");
        Hook("getaddrinfo", (LPVOID)HkGai, &oGai);
        Hook("GetAddrInfoW", (LPVOID)HkGaiW, &oGaiW);
        Hook("GetAddrInfoExW", (LPVOID)HkGaiExW, &oGaiExW);
        {
            LoadLibraryW(L"dnsapi.dll");
            LPVOID target = nullptr;
            MH_STATUS st = MH_CreateHookApiEx(L"dnsapi", "DnsQueryEx", (LPVOID)HkDqx, (LPVOID*)&oDqx, &target);
            if (st == MH_OK) st = MH_EnableHook(target);
            if (st != MH_OK) WLog("handler DnsQueryEx failed (" + std::to_string((int)st) + ")");
        }
        bool anyPort = false;
        for (const auto& p : gPins) anyPort |= !p.port.empty();
        if (anyPort)
        {
            LoadLibraryW(L"winhttp.dll");
            LPVOID target = nullptr;
            MH_STATUS st = MH_CreateHookApiEx(L"winhttp", "WinHttpConnect", (LPVOID)HkWhc, (LPVOID*)&oWhc, &target);
            if (st == MH_OK) st = MH_EnableHook(target);
            if (st != MH_OK) WLog("handler WinHttpConnect failed (" + std::to_string((int)st) + ")");
        }
        for (const auto& p : gPins) WLog("host override from the launcher: " + p.host + " = " + p.ip + (p.port.empty() ? "" : " port " + p.port));
    }

    void Install()
    {
        static std::atomic<bool> done{ false };
        if (done.exchange(true)) return;
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll || !GetProcAddress(ntdll, "wine_get_version")) return;   // Windows: nothing to fix
        MH_Initialize();   // already done at start-up normally; harmless again
        LoadLibraryW(L"ws2_32.dll");
        Hook("WSASendMsg", (LPVOID)HkSendMsg, &oSendMsg);
        Hook("WSAIoctl", (LPVOID)HkIoctl, &oIoctl);
        Hook("setsockopt", (LPVOID)HkSetOpt, &oSetOpt);
        Hook("getsockopt", (LPVOID)HkGetOpt, &oGetOpt);
        Hook("sendto", (LPVOID)HkSendTo, &oSendTo);
        Hook("WSASendTo", (LPVOID)HkWSASendTo, &oWSASendTo);
        Hook("ioctlsocket", (LPVOID)HkIoctlSocket, &oIoctlSocket);
        Hook("bind", (LPVOID)HkBind, &oBind);
        WLog("Wine: voice network calls wrapped (failures are logged) - WineSockFix 2026-10-13d");
    }
}
