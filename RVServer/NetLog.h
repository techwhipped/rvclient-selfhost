// NetLog.h - lightweight file logger for replication diagnostics.
// Console printf was removed elsewhere because AllocConsole() steals keyboard
// focus from the game window; this writes to <exe dir>\NetDebug.log instead.
#pragma once

#include <windows.h>
#include <string>
#include <fstream>
#include <mutex>

inline std::mutex& NetLogMutex()
{
	static std::mutex m;
	return m;
}

inline const std::string& NetLogPath()
{
	static std::string path = []() {
		char exePath[MAX_PATH] = { 0 };
		GetModuleFileNameA(NULL, exePath, MAX_PATH);
		std::string p(exePath);
		p = p.substr(0, p.find_last_of("\\/")) + "\\NetDebug.log";
		return p;
	}();
	return path;
}

inline void NetLog(const std::string& message)
{
	std::lock_guard<std::mutex> lock(NetLogMutex());
	SYSTEMTIME st;
	GetLocalTime(&st);
	char ts[32];
	sprintf_s(ts, "[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
	std::ofstream f(NetLogPath(), std::ios::app);
	if (f.is_open())
	{
		f << ts << message << std::endl;
	}
}
