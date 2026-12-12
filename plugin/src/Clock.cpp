#include "Clock.h"

#include <windows.h>   // only header here: no CommonLibSSE include in this file

namespace Conduit::Clock {

    std::uint64_t TickMs() noexcept { return ::GetTickCount64(); }

    std::uint64_t WallMs() noexcept {
        FILETIME ft;
        ::GetSystemTimeAsFileTime(&ft);
        const std::uint64_t t = (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        return (t - 116444736000000000ull) / 10000ull;
    }

    std::uint32_t ThreadId() noexcept { return ::GetCurrentThreadId(); }

}
