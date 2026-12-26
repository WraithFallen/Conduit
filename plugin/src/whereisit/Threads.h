// Conduit port of Where Is It (GPL-3.0, see Search.h): its two detached threads are counted so the logic DLL
// is never unloaded while one still runs (ConduitLogic_Busy adds LiveThreads()).
// the count reaching zero is not a join; the thread still returns through this DLL's code
// after ThreadDone runs, and the host's 300 ms grace was a guess. Each worker now holds its own reference on the
// logic DLL (PinModule) and drops it with FreeLibraryAndExitThread, which never returns into the DLL, so an
// unload by the host only unmaps the image once the last worker has left it.
#pragma once
#include <Windows.h>
#include <atomic>

namespace ifd
{
	inline std::atomic<int> g_liveThreads{ 0 };
	inline int LiveThreads() { return g_liveThreads.load(); }
	struct ThreadDone
	{
		~ThreadDone() { --g_liveThreads; }
	};

	// a reference on the module that holds this code (null if it cannot be taken: the worker then simply returns)
	inline HMODULE PinModule()
	{
		HMODULE h = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&g_liveThreads), &h);
		return h;
	}

	// the last statement of a worker: drop the pin without returning into this module
	inline void ExitPinned(HMODULE a_pin)
	{
		if (a_pin) {
			FreeLibraryAndExitThread(a_pin, 0);
		}
	}
}
