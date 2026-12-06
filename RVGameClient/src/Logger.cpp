#include "pch.h"
#include "Logger.h"

#include <fstream>
#include <mutex>

namespace RVLog
{
	static std::mutex& LogMutex()
	{
		static std::mutex m;
		return m;
	}

	static const std::string& LogPath()
	{
		static std::string path = []() {
			char exePath[MAX_PATH] = { 0 };
			GetModuleFileNameA(NULL, exePath, MAX_PATH);
			std::string p(exePath);
			p = p.substr(0, p.find_last_of("\\/")) + "\\RVClient_v1.log";
			return p;
		}();
		return path;
	}

	// Kept open for the process's life instead of open+write+close per call - re-opening a file
	// handle from scratch on every single log line was a real, measured perf problem: confirmed
	// live that INPUTSRC diagnostic spam alone accounted for ~80% of all log lines in a single
	// session (325k of 410k), meaning hundreds of thousands of open/flush/close cycles on the
	// game thread - a very plausible cause of the keyboard/mouse-specific lag reported live
	// (mouse movement/hover re-triggers OnInputSourceChanged far more often than a gamepad does,
	// so KB+M users hit this cost far harder). Since then the per-line std::endl flush was also
	// replaced with a throttled 5s flush (see RVLog::Line) - the log tail can lose at most the
	// last ~5 seconds on a hard crash, a trade worth it to keep the hot path cheap.
	static bool s_StreamOpened = false;

	static std::ofstream& LogStream()
	{
		static std::ofstream f(LogPath(), std::ios::app);
		s_StreamOpened = true;
		return f;
	}

	// ERRORS-ONLY by default. Every milestone/diagnostic line used to be written,
	// which grew RVClient_v1.log past a million lines and put file I/O plus a
	// mutex on the game thread for nothing a player needs. Now only lines that
	// report a problem are kept; the rest are dropped before touching the file.
	//
	// Full logging for diagnosis: launch with -RVVerboseLog, or set the
	// environment variable RVCLIENT_VERBOSE_LOG=1.
	// OFF by default (players opt in - launcher Settings > Game > Save game logs): nothing is
	// written and no log file is created. The launcher turns it on by writing RVClient.logging
	// next to the game exe: "on" = errors only, "full" = everything. -RVVerboseLog or
	// RVCLIENT_VERBOSE_LOG=1 still force full logging for diagnosis.
	enum class Mode { Off, Errors, Full };
	static Mode LogMode()
	{
		static const Mode m = []() {
			if (wcsstr(GetCommandLineW(), L"-RVVerboseLog")) return Mode::Full;
			char buf[8] = { 0 };
			const DWORD n = GetEnvironmentVariableA("RVCLIENT_VERBOSE_LOG", buf, sizeof(buf));
			if (n > 0 && n < sizeof(buf) && buf[0] != '0') return Mode::Full;
			char exePath[MAX_PATH] = { 0 };
			GetModuleFileNameA(NULL, exePath, MAX_PATH);
			std::string p(exePath);
			p = p.substr(0, p.find_last_of("\\/")) + "\\RVClient.logging";
			std::ifstream in(p);
			if (!in) return Mode::Off;
			std::string v;
			std::getline(in, v);
			return v.rfind("full", 0) == 0 ? Mode::Full : Mode::Errors;
		}();
		return m;
	}
	static bool Verbose() { return LogMode() == Mode::Full; }

	static bool IsErrorLine(const std::string& Tag, const std::string& Message)
	{
		// Reflection dumps list UFunction names ("...ErrorPopup", "Invalidate...")
		// and would match below - they are diagnostics, never errors.
		if (Message.find("-dump class ") != std::string::npos) return false;

		static const char* const kWords[] = {
			"error", "fail", "exception", "crash", "fatal", "denied",
			"invalid", "could not", "couldn't", "unable", "timed out", "timeout"
		};
		std::string s = Tag + " " + Message;
		for (char& c : s)
			if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
		for (const char* w : kWords)
			if (s.find(w) != std::string::npos) return true;
		return false;
	}

	static thread_local bool t_Always = false;

	void Always(const std::string& Tag, const std::string& Message)
	{
		t_Always = true;
		Line(Tag, Message);
		t_Always = false;
	}

	void Line(const std::string& Tag, const std::string& Message)
	{
		if (LogMode() == Mode::Off) return;
		if (!t_Always && !Verbose() && !IsErrorLine(Tag, Message)) return;

		std::lock_guard<std::mutex> lock(LogMutex());
		SYSTEMTIME st;
		GetLocalTime(&st);
		char ts[32];
		sprintf_s(ts, "[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
		std::ofstream& f = LogStream();
		if (f.is_open())
		{
			// WHICH DAY, AND WHICH CLOCK. Every line carries a time but no date, which is useless
			// the moment a log spans midnight or crosses a border - a player's 14:05 and ours are
			// not the same moment. So the date and this machine's offset from UTC are written once,
			// and again the first time anything is logged on a new day.
			static WORD s_Day = 0, s_Month = 0, s_Year = 0;
			if (st.wDay != s_Day || st.wMonth != s_Month || st.wYear != s_Year)
			{
				s_Day = st.wDay; s_Month = st.wMonth; s_Year = st.wYear;
				TIME_ZONE_INFORMATION tz{};
				const DWORD kind = GetTimeZoneInformation(&tz);
				long bias = tz.Bias + (kind == TIME_ZONE_ID_DAYLIGHT ? tz.DaylightBias : kind == TIME_ZONE_ID_STANDARD ? tz.StandardBias : 0);
				const char sign = bias <= 0 ? '+' : '-';   // Bias is UTC = local + bias, so the sign flips
				if (bias < 0) bias = -bias;
				char day[96];
				sprintf_s(day, "===== %04u-%02u-%02u  (local time, UTC%c%02ld:%02ld) =====\n",
					st.wYear, st.wMonth, st.wDay, sign, bias / 60, bias % 60);
				f << day;
			}
			f << ts << "[" << Tag << "] " << Message << '\n';
			// Throttled flush instead of a per-line std::endl: with diagnostic logging
			// (especially INPUTSRC) enabled this was hundreds of thousands of flushes per
			// session - a real, measured cost on the game thread. Flush every 5s so a crash
			// still doesn't cost more than the last few seconds of the log tail.
			static ULONGLONG s_LastFlush = 0;
			const ULONGLONG now = GetTickCount64();
			if (now - s_LastFlush >= 5000) { f.flush(); s_LastFlush = now; }
		}
	}

	void Flush()
	{
		std::lock_guard<std::mutex> lock(LogMutex());
		if (!s_StreamOpened) return;   // nothing written yet - don't create the file just to flush it
		std::ofstream& f = LogStream();
		if (f.is_open())
			f.flush();
	}
}
