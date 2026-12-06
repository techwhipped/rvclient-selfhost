#pragma once

namespace CG
{
	class UObject;
	class UFunction;
}

// Keeps the frontend tab shortcuts (1 and 2) working after the options menu is
// closed. See FrontendTabFix.cpp for why the frontend can leave them disabled.
namespace FrontendTabFix
{
	void Tick();
	bool OnProcessEvent(CG::UObject* Object, CG::UFunction* Function, void* Parms);
}
