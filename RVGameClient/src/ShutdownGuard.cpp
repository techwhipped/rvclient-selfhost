#include "pch.h"
#include "ShutdownGuard.h"

#include <atomic>

namespace
{
	std::atomic<bool> g_ShuttingDown{ false };
}

namespace ShutdownGuard
{
	void MarkShuttingDown()
	{
		g_ShuttingDown.store(true, std::memory_order_relaxed);
	}

	bool IsShuttingDown()
	{
		return g_ShuttingDown.load(std::memory_order_relaxed);
	}
}
