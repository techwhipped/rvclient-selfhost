// CrashGuard.h - last-resort crash resilience. The game has been observed crashing silently a
// few minutes into a real match, with no log line at all right before it (not one of our own
// tracked Tick functions, not a SaveTracer hook, nothing) - confirmed reproducing even on a pure
// v1.5 build with none of this session's changes, so the actual fault is somewhere we don't have
// a name for yet. Two independent layers:
//
// 1. InstallCrashLogger() - a process-wide top-level exception filter (SetUnhandledExceptionFilter).
//    Catches literally anything, on any thread, that would otherwise silently kill the process,
//    and logs the exception code + faulting module/offset before letting it terminate. This is
//    the missing piece needed to actually find the real cause next time it happens - can't fix
//    what we can't see.
// 2. RunGuarded(Fn, Where) - wraps a single call in SEH (__try/__except) so a fault reachable
//    from OUR OWN hook logic gets caught and skipped instead of taking the whole game down. This
//    is real recovery (the game keeps running), but only covers faults reachable from wherever
//    it's used - it can't protect against a fault on a different thread or deep inside the
//    engine's own native code outside any call we make.
#pragma once

#include <string>
#include <functional>

namespace CrashGuard
{
	// Call once, early in DLL init (before InstallHooks()), so the widest possible window is
	// covered by the top-level catch.
	void InstallCrashLogger();

	// Runs Fn() inside a structured-exception guard. If Fn() (or anything it calls) raises a
	// hardware exception (access violation, etc.), logs it under "CRASHGUARD" with the given
	// Where tag and the faulting module+offset, then returns instead of propagating - the caller
	// simply skips that tick's worth of work rather than crashing the whole process. Returns true
	// if Fn() ran to completion without faulting.
	bool RunGuarded(const std::function<void()>& Fn, const char* Where);

	// --- Allocation-free variant, for HOT paths -------------------------------
	//
	// The std::function overload above is fine for the per-frame tick batch (a
	// dozen calls per frame), but it is the wrong tool for TracedProcessEvent,
	// which wraps EVERY UObject::ProcessEvent call in the game - thousands per
	// second. Constructing a std::function from a lambda that captures more than
	// a couple of pointers exceeds MSVC's small-buffer optimisation, so each call
	// HEAP-ALLOCATES and frees a control block. On the game thread, at that rate,
	// that is pure overhead on top of the SEH frame we actually want.
	//
	// RunGuardedFast takes the callable by template reference instead: no type
	// erasure, no allocation, and the compiler can inline the body straight into
	// the __try. Identical crash semantics - the SEH filter and logging are shared
	// with the std::function version via RunGuardedSEH below.
	//
	// Kept separate rather than replacing RunGuarded so existing call sites are
	// untouched; only the hot paths need to opt in.
	namespace detail
	{
		// The __try/__except cannot live in a function that also needs C++ object
		// unwinding, so the guard body is factored into this plain shim which the
		// template calls through a function pointer.
		bool GuardedInvoke(void (*Thunk)(void*), void* Ctx, const char* Where);
	}

	template <typename Fn>
	inline bool RunGuardedFast(Fn&& fn, const char* Where)
	{
		// Thunk gives the SEH shim a plain C-callable entry point that knows how to
		// call this particular lambda type, with the lambda itself passed as context.
		// No allocation, no std::function, no virtual dispatch.
		auto Thunk = [](void* ctx) { (*static_cast<Fn*>(ctx))(); };
		return detail::GuardedInvoke(Thunk, (void*)&fn, Where);
	}
}
