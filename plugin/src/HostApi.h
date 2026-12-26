#pragma once
// the boundary between the permanent HOST DLL (Vahlok_Conduit.dll) and the swappable LOGIC
// DLL (Vahlok_ConduitLogic.dll). The CRT is static, so each DLL has its own heap: only plain C data crosses. A string
// returned across the boundary lives in a thread_local buffer of the side that returned it and is valid until that
// side's next call on the same thread: copy it at once.
#include <cstdint>

namespace SKSE { struct LoadInterface; }

extern "C" {
    struct ConduitHostApi {
        std::uint32_t version;                                   // kConduitHostApiVersion
        const SKSE::LoadInterface* skse;                         // SKSE's load interface (valid for the process)
        void (*log)(int level, const char* message);             // spdlog level numbers
        // Host services by name, JSON in and out: events_drain, events_muted, events_dropped, events_wait_for,
        // record_start / record_stop / record_status, replay_start / replay_stop / replay_status, frames_start / frames_stop, enb_get / enb_set / enb_changes / enb_revert.
        const char* (*call)(const char* name, const char* argsJson);
        std::uint64_t (*currentSeq)();
        int (*loadingScreenActive)();
        int (*gameLoads)();
        int (*sessionStarted)();
        int (*sessionStaleNewGame)();
    };
    inline constexpr std::uint32_t kConduitHostApiVersion = 1;

    // Exported by the logic DLL.
    using ConduitLogicInit_t = int (*)(const ConduitHostApi*);       // 0 = ok
    using ConduitLogicHandle_t = const char* (*)(const char* requestLine);
    using ConduitLogicGameEvent_t = void (*)(int kind);              // see LogicGameEvent
    using ConduitLogicBusy_t = const char* (*)();                    // JSON: {"busy":N, ...parts}
    using ConduitLogicShutdown_t = void (*)();
}

namespace Conduit {
    enum LogicGameEvent : int { kLogicGameLoaded = 1, kLogicNewGame = 2, kLogicLoadGameEvent = 3,
                                kLogicPreLoad = 4, kLogicSave = 5, kLogicMainMenu = 6 };
}
