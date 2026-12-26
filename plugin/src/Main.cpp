#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <spdlog/sinks/basic_file_sink.h>

#include <chrono>
#include <thread>

#include "Helpers.h"
#include "WorldManager.h"
#include "PipeServer.h"
#include "EventSystem.h"
#include "Recorder.h"
#include "HostApi.h"

namespace Conduit::HostLogic {   // HostSide.cpp
    void SetSkse(const SKSE::LoadInterface* a_skse);
    void LoadAtStartup();
    void GameEvent(int kind);
}

namespace {
    std::unique_ptr<Conduit::PipeServer> g_pipeServer;

    void MessageCallback(SKSE::MessagingInterface::Message* a_msg) {
        switch (a_msg->type) {
            case SKSE::MessagingInterface::kDataLoaded:
                SKSE::log::info("Game data loaded, starting systems...");

                // Console output: no hook needed — commands open console menu briefly

                Conduit::EventSystem::GetSingleton().Register();
                Conduit::Recorder::Get().RegisterInputSink();   // R1 (records only while recording)
                SKSE::log::info("Event system registered");
                Conduit::HostLogic::LoadAtStartup();   // the swappable handlers
                g_pipeServer = std::make_unique<Conduit::PipeServer>();
                g_pipeServer->Start();
                SKSE::log::info("Pipe server started on \\\\.\\pipe\\VahlokConduit");
                break;

            case SKSE::MessagingInterface::kPreLoadGame:
                SKSE::log::info("Game loading...");
                Conduit::HostLogic::GameEvent(Conduit::kLogicPreLoad);   // live ref edits go back first
                break;

            case SKSE::MessagingInterface::kSaveGame:   // sent before the engine writes the save
                Conduit::HostLogic::GameEvent(Conduit::kLogicSave);
                break;

            case SKSE::MessagingInterface::kPostLoadGame: {
                // SKSE passes the result AS the pointer value (data = (void*)success, dataLen 1), not a pointer to a
                // bool: dereferencing it read address 0x1 and would crash every successful load
                const bool ok = a_msg->data != nullptr;
                Conduit::WorldManager::ForgetStartMarker();   // never trust a marker from another save
                if (ok) ++Conduit::Helpers::Session().started;
                SKSE::log::info("Game loaded (ok={}, games this process: {})", ok,
                                Conduit::Helpers::Session().started);
                break;
            }

            case SKSE::MessagingInterface::kNewGame: {
                // a second game in one process gets a broken Papyrus VM (see Helpers::SessionGames).
                auto& s = Conduit::Helpers::Session();
                Conduit::HostLogic::GameEvent(Conduit::kLogicNewGame);   // drops the start marker and the last game's ref edits
                const int before = s.started++;
                if (before > 0) {
                    s.staleNewGame = true;
                    SKSE::log::warn("NEW GAME AFTER {} EARLIER GAME(S) IN THIS PROCESS: Papyrus script binding is broken "
                                    "list-wide on this game. Quit and relaunch Skyrim before any test.", before);
                    // Shown once the new game is up; a message box survives the loading screen, a notification may not.
                    std::thread([]() {
                        std::this_thread::sleep_for(std::chrono::seconds(20));
                        SKSE::GetTaskInterface()->AddTask([]() {
                            RE::DebugMessageBox("Vahlok Conduit: this new game was started after another game in the "
                                                "same Skyrim session, so many quest scripts failed to bind. Quit and "
                                                "relaunch Skyrim before starting a new game.");
                        });
                    }).detach();
                } else {
                    SKSE::log::info("New game (first game in this process)");
                }
                break;
            }
        }
    }

    // CreateMutexW / GetLastError come from windows.h, declared here at use instead of including it (it must follow every
    // CommonLibSSE include, and Main.cpp's include list is long).
    extern "C" __declspec(dllimport) void* __stdcall CreateMutexW(void*, int, const wchar_t*);
    extern "C" __declspec(dllimport) unsigned long __stdcall GetLastError();

    void InitializeLogging() {
        auto path = SKSE::log::log_directory();
        if (!path) {
            SKSE::stl::report_and_fail("Failed to find SKSE log directory");
        }
        // SkyLink upstream BUG-098 (MIT): the sink truncates on open, so a second game launch emptied the running game's
        // log. A named mutex held for the process lifetime tells a second instance to write its own file instead.
        constexpr unsigned long kErrorAlreadyExists = 183;  // ERROR_ALREADY_EXISTS
        static void* instanceMutex = CreateMutexW(nullptr, 0, L"Local\\VahlokConduitLog");
        const bool second = instanceMutex && GetLastError() == kErrorAlreadyExists;
        *path /= second ? "Vahlok_Conduit-second.log" : "Vahlok_Conduit.log";
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
        auto log = std::make_shared<spdlog::logger>("global log", std::move(sink));
        // flush on warn and every second instead of on every info line (each request and response was a
        // synchronous flush on the pipe thread). A crash still loses at most ~1 s of info lines; warn/error are immediate.
        // VAHLOK_CONDUIT_DEBUG=1 adds the full request/response bodies (debug level).
        char* dbg = nullptr;
        size_t dbgLen = 0;
        const bool debug = _dupenv_s(&dbg, &dbgLen, "VAHLOK_CONDUIT_DEBUG") == 0 && dbg && dbg[0] == '1';
        free(dbg);
        log->set_level(debug ? spdlog::level::debug : spdlog::level::info);
        log->flush_on(spdlog::level::warn);
        spdlog::set_default_logger(std::move(log));
        spdlog::flush_every(std::chrono::seconds(1));
    }
}

SKSEPluginInfo(
    .Version = { 1, 0, 0, 0 },
    .Name = "Vahlok_Conduit",
    .Author = "Conduit",
    .RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary
)

SKSEPluginLoad(const SKSE::LoadInterface* a_skse) {
    InitializeLogging();
    SKSE::log::info("Vahlok_Conduit v1.0.0 loading...");

    SKSE::Init(a_skse);
    Conduit::HostLogic::SetSkse(a_skse);   // handed to the logic DLL

    // Console output capture: opens console menu briefly during command execution

    auto messaging = SKSE::GetMessagingInterface();
    if (!messaging->RegisterListener(MessageCallback)) {
        SKSE::log::error("Failed to register messaging listener");
        return false;
    }

    SKSE::log::info("Vahlok_Conduit loaded successfully");
    return true;
}
