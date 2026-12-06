#include "pch.h"
#include "CrashGuard.h"
#include "Logger.h"

#include <sstream>
#include <iomanip>

namespace
{
	// Resolves an address to "<module file name>+0x<offset>", or "<unknown module>+0x<address>"
	// if it doesn't fall inside any currently-loaded module (e.g. JIT'd/generated code, or a
	// freed/unmapped page - itself useful diagnostic information).
	std::string DescribeAddress(void* Addr)
	{
		HMODULE hModule = nullptr;
		if (!GetModuleHandleExA(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(Addr), &hModule) || !hModule)
		{
			std::ostringstream oss;
			oss << "<unknown module>+0x" << std::hex << reinterpret_cast<uintptr_t>(Addr);
			return oss.str();
		}

		char PathBuf[MAX_PATH] = { 0 };
		GetModuleFileNameA(hModule, PathBuf, MAX_PATH);
		std::string Path(PathBuf);
		size_t Slash = Path.find_last_of("\\/");
		std::string FileName = (Slash == std::string::npos) ? Path : Path.substr(Slash + 1);

		const uintptr_t Offset = reinterpret_cast<uintptr_t>(Addr) - reinterpret_cast<uintptr_t>(hModule);
		std::ostringstream oss;
		oss << FileName << "+0x" << std::hex << Offset;
		return oss.str();
	}

	std::string DescribeExceptionCode(DWORD Code)
	{
		switch (Code)
		{
		case EXCEPTION_ACCESS_VIOLATION: return "ACCESS_VIOLATION";
		case EXCEPTION_STACK_OVERFLOW: return "STACK_OVERFLOW";
		case EXCEPTION_ILLEGAL_INSTRUCTION: return "ILLEGAL_INSTRUCTION";
		case EXCEPTION_INT_DIVIDE_BY_ZERO: return "INT_DIVIDE_BY_ZERO";
		case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "ARRAY_BOUNDS_EXCEEDED";
		case EXCEPTION_DATATYPE_MISALIGNMENT: return "DATATYPE_MISALIGNMENT";
		default:
		{
			std::ostringstream oss;
			oss << "0x" << std::hex << Code;
			return oss.str();
		}
		}
	}

	// Plain helper, no C++ objects in scope - __try is illegal in any function that also
	// needs object unwinding (C2712), which LogException below does not qualify for
	// (it's full of std::string/std::ostringstream). Reading [Rsp] speculatively can fault
	// again (e.g. if the stack itself is corrupt), hence the guard.
	uintptr_t TryReadPointer(uintptr_t Address)
	{
		__try { return *reinterpret_cast<uintptr_t*>(Address); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
	}

	// Called from a filter expression (either the top-level handler or RunGuarded's __except) -
	// EXCEPTION_POINTERS is only valid while the exception context is still live, i.e. exactly
	// while this filter is being evaluated, which is why every field of interest is read and
	// logged here rather than stashed for later.
	void LogException(const char* Tag, const char* Where, EXCEPTION_POINTERS* Ep)
	{
		if (!Ep || !Ep->ExceptionRecord)
		{
			RVLog::Line(Tag, std::string("Exception in ") + Where + " (no exception record available)");
			return;
		}

		const DWORD Code = Ep->ExceptionRecord->ExceptionCode;
		void* FaultAddr = Ep->ExceptionRecord->ExceptionAddress;
		std::string Location = DescribeAddress(FaultAddr);

		std::string Detail;
		if (Code == EXCEPTION_ACCESS_VIOLATION && Ep->ExceptionRecord->NumberParameters >= 2)
		{
			const bool bWrite = Ep->ExceptionRecord->ExceptionInformation[0] != 0;
			const uintptr_t TargetAddr = static_cast<uintptr_t>(Ep->ExceptionRecord->ExceptionInformation[1]);
			std::ostringstream oss;
			oss << " (" << (bWrite ? "write" : "read") << " to 0x" << std::hex << TargetAddr << ")";
			Detail = oss.str();
		}

		// If the fault landed inside a CRT leaf like memcpy (identified by DescribeAddress
		// resolving to vcruntime140.dll), the x64 calling convention puts its first three
		// args in RCX/RDX/R8 and, since it's a leaf call with no stack frame yet, the return
		// address sits directly at [RSP] - that return address is the actual call site inside
		// the game's own code, which is the piece Ghidra needs and a bare exception address
		// inside a shared CRT function can't provide on its own. Best-effort: only valid for
		// exactly this leaf-call shape, but costs nothing to log when it's wrong.
		std::string CallSite;
		if (Ep->ContextRecord)
		{
			const CONTEXT* Ctx = Ep->ContextRecord;
			const uintptr_t ReturnAddr = TryReadPointer(Ctx->Rsp);
			std::ostringstream oss;
			oss << " [RCX=0x" << std::hex << Ctx->Rcx << " RDX=0x" << Ctx->Rdx << " R8=0x" << Ctx->R8;
			if (ReturnAddr)
				oss << " ReturnAddr=" << DescribeAddress(reinterpret_cast<void*>(ReturnAddr));
			oss << "]";
			CallSite = oss.str();
		}

		RVLog::Line(Tag, std::string("Exception ") + DescribeExceptionCode(Code) + " in " + Where +
			" at " + Location + Detail + CallSite + " (thread " + std::to_string(GetCurrentThreadId()) + ")");
	}

	LONG WINAPI TopLevelFilter(EXCEPTION_POINTERS* Ep)
	{
		LogException("CRASH", "top-level (uncaught anywhere else)", Ep);
		// Can't safely resume execution from an arbitrary, truly-uncaught fault here - the
		// faulting instruction hasn't been fixed, so EXCEPTION_CONTINUE_EXECUTION would just
		// re-fault immediately (usually in a tight loop). This at least guarantees the crash is
		// finally logged with a real module+offset instead of the log just going silent, which is
		// the prerequisite for actually fixing it next time.
		return EXCEPTION_EXECUTE_HANDLER;
	}

	LONG RunGuardedFilter(DWORD /*Code*/, EXCEPTION_POINTERS* Ep, const char* Where)
	{
		LogException("CRASHGUARD", Where, Ep);
		return EXCEPTION_EXECUTE_HANDLER;
	}
}

void CrashGuard::InstallCrashLogger()
{
	SetUnhandledExceptionFilter(TopLevelFilter);
	RVLog::Line("CRASH", "Top-level crash logger installed");
}

bool CrashGuard::RunGuarded(const std::function<void()>& Fn, const char* Where)
{
	__try
	{
		Fn();
	}
	__except (RunGuardedFilter(GetExceptionCode(), GetExceptionInformation(), Where))
	{
		return false;
	}
	return true;
}

// Allocation-free guard shim - see RunGuardedFast in CrashGuard.h.
//
// Deliberately takes a plain function pointer + void* rather than any C++ callable:
// __try/__except cannot coexist with objects that need unwinding in the same
// function, and this way the only things in scope are POD. Same filter, so the
// crash logging and recovery behaviour are identical to RunGuarded above.
bool CrashGuard::detail::GuardedInvoke(void (*Thunk)(void*), void* Ctx, const char* Where)
{
	__try
	{
		Thunk(Ctx);
	}
	__except (RunGuardedFilter(GetExceptionCode(), GetExceptionInformation(), Where))
	{
		return false;
	}
	return true;
}
