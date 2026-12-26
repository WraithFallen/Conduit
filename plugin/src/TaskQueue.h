#pragma once

#include <functional>
#include <cstdint>
#include <future>

#include <nlohmann/json.hpp>

namespace Conduit {

    using json = nlohmann::json;

    // Dispatches work to the game's main thread via SKSE task interface
    // and returns results via std::future
    class TaskQueue {
    public:
        // Submit work to the game thread. Blocks the calling thread until complete.
        // Throws on timeout (default 5 seconds).
        static json RunOnGameThread(std::function<json()> work, int timeoutMs = 5000);

        // GetTickCount64 when the LAST completed RunOnGameThread call on THIS (calling) thread started and finished
        // on the game thread. Protocol resets it before dispatch and reads it after, for the response's clock block.
        struct GameThreadSpan { std::uint64_t start = 0, done = 0; };
        static GameThreadSpan& LastSpan();

        // Game-thread jobs stopped by the hardware-fault guard since this DLL loaded (upstream FEAT-220).
        static std::uint32_t FaultCount();
        // queue a game-thread task that is COUNTED until the game has run and destroyed it, so the logic
        // DLL can tell when no queued task still points into its code. Use this instead of SKSE AddTask.
        static void Post(std::function<void()> fn);
        static int LiveTasks();
    };

}
