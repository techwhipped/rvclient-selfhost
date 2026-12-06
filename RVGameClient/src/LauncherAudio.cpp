// LauncherAudio.cpp - see LauncherAudio.h.
//
// Wire format (both directions), little endian: [u8 type][u32 payload length][payload]
//   'H' game -> launcher  "RVAUDIO1"                    hello, once per connection
//   'O' game -> launcher  u8 1/0                         open / close the microphone
//   'P' game -> launcher  960 x (float L, float R)       20 ms of the voice mix, 48 kHz
//   'M' launcher -> game  960 x float                    20 ms of microphone, 48 kHz mono
#include "pch.h"
#include "LauncherAudio.h"
#include "Logger.h"
#include "ShutdownGuard.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <cstring>

#pragma comment(lib, "Ws2_32.lib")

using namespace std;

namespace
{
    constexpr uint16_t kPort = 47818;
    constexpr size_t   kMicQueueMax = 10;    // 200 ms - older mic audio is dropped

    atomic<bool>   gActive{ false };
    atomic<bool>   gStop{ false };
    atomic<SOCKET> gSock{ INVALID_SOCKET };
    atomic<bool>   gMicOpen{ false };
    mutex          gSendLock;                // one writer at a time on the socket
    mutex          gMicLock;
    deque<vector<float>> gMic;

    void ALog(const string& m) { RVLog::Line("VOICE", "[launcher audio] " + m); }

    bool SendAll(SOCKET s, const char* p, int n)
    {
        while (n > 0)
        {
            const int w = send(s, p, n, 0);
            if (w <= 0) return false;
            p += w; n -= w;
        }
        return true;
    }

    bool SendMsg(char type, const void* payload, uint32_t len)
    {
        const SOCKET s = gSock.load();
        if (s == INVALID_SOCKET) return false;
        char hdr[5];
        hdr[0] = type;
        memcpy(hdr + 1, &len, 4);
        lock_guard<mutex> hold(gSendLock);
        return SendAll(s, hdr, 5) && (len == 0 || SendAll(s, (const char*)payload, (int)len));
    }

    bool RecvAll(SOCKET s, char* p, int n)
    {
        while (n > 0)
        {
            const int r = recv(s, p, n, 0);
            if (r <= 0) return false;
            p += r; n -= r;
        }
        return true;
    }

    SOCKET TryConnect()
    {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return s;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kPort);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(s, (sockaddr*)&a, sizeof(a)) != 0) { closesocket(s); return INVALID_SOCKET; }
        BOOL noDelay = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));
        DWORD sendTimeout = 500;   // a stuck launcher can't stall the audio thread for long
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sendTimeout, sizeof(sendTimeout));
        return s;
    }

    void Drop(SOCKET s)
    {
        SOCKET cur = s;
        if (gSock.compare_exchange_strong(cur, INVALID_SOCKET)) closesocket(s);
    }

    // Reads mic frames; on a lost connection reconnects every 2 s (launcher restarted).
    void ReaderThread()
    {
        vector<char> buf;
        while (!gStop.load() && !ShutdownGuard::IsShuttingDown())
        {
            SOCKET s = gSock.load();
            if (s == INVALID_SOCKET)
            {
                this_thread::sleep_for(chrono::seconds(2));
                s = TryConnect();
                if (s == INVALID_SOCKET) continue;
                gSock = s;
                SendMsg('H', "RVAUDIO1", 8);
                const uint8_t open = gMicOpen.load() ? 1 : 0;
                SendMsg('O', &open, 1);
                ALog("launcher audio reconnected");
            }
            char hdr[5];
            if (!RecvAll(s, hdr, 5)) { Drop(s); ALog("launcher audio disconnected"); continue; }
            uint32_t len = 0;
            memcpy(&len, hdr + 1, 4);
            if (len > 1 << 20) { Drop(s); continue; }
            buf.resize(len);
            if (len && !RecvAll(s, buf.data(), (int)len)) { Drop(s); continue; }
            if (hdr[0] == 'M' && len == LauncherAudio::kFrame * sizeof(float))
            {
                vector<float> f(LauncherAudio::kFrame);
                memcpy(f.data(), buf.data(), len);
                lock_guard<mutex> hold(gMicLock);
                gMic.push_back(move(f));
                while (gMic.size() > kMicQueueMax) gMic.pop_front();
            }
        }
    }
}

namespace LauncherAudio
{
    bool Start(uint32_t timeoutMs)
    {
        if (gActive.load()) return true;
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        const ULONGLONG until = GetTickCount64() + timeoutMs;
        SOCKET s = INVALID_SOCKET;
        while ((s = TryConnect()) == INVALID_SOCKET && GetTickCount64() < until)
            this_thread::sleep_for(chrono::milliseconds(250));
        if (s == INVALID_SOCKET)
        {
            WSACleanup();
            ALog("no launcher audio on 127.0.0.1:" + to_string(kPort) + " - using the game's own audio");
            return false;
        }
        gSock = s;
        gActive = true;
        SendMsg('H', "RVAUDIO1", 8);
        thread(ReaderThread).detach();
        ALog("voice audio through the launcher (127.0.0.1:" + to_string(kPort) + ")");
        return true;
    }

    bool Active() { return gActive.load(); }
    bool Connected() { return gSock.load() != INVALID_SOCKET; }

    void SendPlayback(const float* left, const float* right)
    {
        if (gSock.load() == INVALID_SOCKET) return;
        float inter[kFrame * 2];
        for (uint32_t i = 0; i < kFrame; i++) { inter[i * 2] = left[i]; inter[i * 2 + 1] = right[i]; }
        if (!SendMsg('P', inter, sizeof(inter))) Drop(gSock.load());
    }

    bool PopMic(float* out)
    {
        lock_guard<mutex> hold(gMicLock);
        if (gMic.empty()) return false;
        memcpy(out, gMic.front().data(), kFrame * sizeof(float));
        gMic.pop_front();
        return true;
    }

    void SetMicOpen(bool open)
    {
        gMicOpen = open;
        if (!open) { lock_guard<mutex> hold(gMicLock); gMic.clear(); }
        const uint8_t v = open ? 1 : 0;
        SendMsg('O', &v, 1);
    }

    void Stop()
    {
        gStop = true;
        const SOCKET s = gSock.exchange(INVALID_SOCKET);
        if (s != INVALID_SOCKET) closesocket(s);
    }
}
