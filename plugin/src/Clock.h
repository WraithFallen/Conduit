#pragma once

#include <cstdint>

namespace Conduit::Clock {

    // the shared clock: GetTickCount64 is the clock other
    // in-process tools stamp with, wall is Unix epoch milliseconds. Every event and every response carries both, so a
    // Conduit command lands on the same timeline as other tools' logs with no correlation step.
    std::uint64_t TickMs() noexcept;
    std::uint64_t WallMs() noexcept;
    std::uint32_t ThreadId() noexcept;

}
