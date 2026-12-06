// Logger.h - lightweight milestone logger for RVGameClient.
//
// Independent implementation (not copied from Beta Version\NetLog.h), following the same
// proven shape: file-based (no AllocConsole - it steals keyboard focus from the game window),
// timestamped, path derived from the host exe's own directory.
#pragma once

#include <string>

namespace RVLog
{
	// Writes "[Tag] message" with a timestamp prefix to <exe dir>\RVClient_v1.log.
	// Errors only by default (lines mentioning error/fail/exception/crash/...);
	// everything is written when the game runs with -RVVerboseLog or
	// RVCLIENT_VERBOSE_LOG=1.
	void Line(const std::string& Tag, const std::string& Message);

	// Like Line, but written in the normal (errors-only) mode too. Only for rare lines the team needs
	// from a player's log - a bug report carries this file - never for anything that repeats per frame.
	void Always(const std::string& Tag, const std::string& Message);

	// Forces the log to disk now, bypassing Line()'s 5s throttled flush.
	//
	// For one-shot diagnostics whose output must survive even if the game is
	// closed or crashes seconds later - a throttled flush can otherwise lose the
	// tail. Do NOT call this per-line on any hot path; the throttle exists
	// because unbounded flushing was a measured cost on the game thread.
	void Flush();
}
