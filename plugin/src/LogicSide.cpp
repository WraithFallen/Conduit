// the LOGIC DLL's side of the bridge.
// - The C exports the host loads (Init / Handle / GameEvent / Busy / Shutdown).
// - The host-owned classes Protocol still calls (EventSystem, Recorder, Replayer) are DEFINED here as forwarders over
//   ConduitHostApi, so Protocol.cpp compiles unchanged in this DLL. Their singletons are never constructed in this
//   DLL: GetSingleton/Get return dummy storage, and every forwarded method ignores `this` (none of them is inline, so
//   no member data is ever read; the linker listed exactly these 16 symbols as the boundary).
#include "WhereIsIt.h"
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <spdlog/sinks/base_sink.h>
#include <atomic>
#include <mutex>
#include <string>

#include "HostApi.h"
#include "Helpers.h"
#include "EventSystem.h"
#include "Recorder.h"
#include "Replayer.h"
#include "Protocol.h"
#include "CameraAim.h"
#include "TestScene.h"
#include "PathCheck.h"
#include "Performance.h"
#include "RecordPreview.h"
#include "RefEdit.h"
#include "ScriptReload.h"
#include "Integrations.h"
#include "TaskQueue.h"
#include "WorldManager.h"

namespace Conduit {
    namespace ScriptStats { void ClearBlocks(); bool StopBlockThread(int timeoutMs); bool BlockThreadRunning(); }
    namespace NPCManager { bool StopWalkWatcher(int timeoutMs); bool WalkWatcherRunning(); }
    namespace PapyrusBridge { int LiveCallbacks(); }
}
namespace TextureReload { int ReleaseAll(); int RetiredCount(); }
using json = nlohmann::json;

namespace {
    const ConduitHostApi* g_host = nullptr;

    json HostCall(const char* name, const json& args = json::object()) {
        if (!g_host) throw std::runtime_error("Conduit logic: host API not set");
        const std::string a = args.dump(-1, ' ', false, json::error_handler_t::replace);
        const char* r = g_host->call(name, a.c_str());
        json out = json::parse(r ? r : "null", nullptr, false);
        if (out.is_object() && out.contains("__hostError")) throw std::runtime_error(out["__hostError"].get<std::string>());
        return out;
    }

    // Every log line of this DLL goes to the host's logger (one Vahlok_Conduit.log), tagged [logic].
    class HostSink final : public spdlog::sinks::base_sink<std::mutex> {
    protected:
        void sink_it_(const spdlog::details::log_msg& m) override {
            if (!g_host) return;
            std::string s(m.payload.data(), m.payload.size());
            g_host->log(static_cast<int>(m.level), s.c_str());
        }
        void flush_() override {}
    };
}

namespace Conduit {
    // ---- Session: the host counts game starts (Main.cpp); this DLL reads the host's numbers.
    namespace Helpers {
        SessionGames& SessionFromHost() {
            thread_local SessionGames s;
            if (g_host) { s.started = g_host->sessionStarted(); s.staleNewGame = g_host->sessionStaleNewGame() != 0; }
            return s;
        }
    }

    json HostService(const char* name, const json& args) { return HostCall(name, args); }   // for Protocol.cpp

    // ---- EventSystem forwarders
    EventSystem& EventSystem::GetSingleton() {
        alignas(EventSystem) static unsigned char storage[sizeof(EventSystem)];
        return *reinterpret_cast<EventSystem*>(storage);
    }
    std::uint64_t EventSystem::CurrentSeq() const { return g_host ? g_host->currentSeq() : 0; }
    bool EventSystem::LoadingScreenActive() { return g_host && g_host->loadingScreenActive() != 0; }
    int EventSystem::GameLoads() { return g_host ? g_host->gameLoads() : 0; }
    std::vector<json> EventSystem::DrainEvents() {
        auto j = HostCall("events_drain");
        return j.is_array() ? j.get<std::vector<json>>() : std::vector<json>{};
    }
    json EventSystem::GetMutedSummary() { return HostCall("events_muted"); }
    json EventSystem::TakeDropped() { return HostCall("events_dropped"); }
    json EventSystem::WaitFor(const std::string& a_type, const json& a_match, std::uint64_t a_sinceSeq, int a_timeoutMs) {
        return HostCall("events_wait_for", {{"type", a_type}, {"match", a_match}, {"since", a_sinceSeq}, {"timeoutMs", a_timeoutMs}});
    }

    // ---- Recorder / Replayer forwarders
    Recorder& Recorder::Get() {
        alignas(Recorder) static unsigned char storage[sizeof(Recorder)];
        return *reinterpret_cast<Recorder*>(storage);
    }
    json Recorder::Start(const std::string& a_path, int a_intervalMs, int a_maxMinutes, const std::string& a_entrySave) {
        return HostCall("record_start", {{"path", a_path}, {"interval", a_intervalMs}, {"maxMinutes", a_maxMinutes}, {"entrySave", a_entrySave}});
    }
    json Recorder::Stop(const std::string& a_reason) { return HostCall("record_stop", {{"reason", a_reason}}); }
    json Recorder::Status() const { return HostCall("record_status"); }

    Replayer& Replayer::Get() {
        alignas(Replayer) static unsigned char storage[sizeof(Replayer)];
        return *reinterpret_cast<Replayer*>(storage);
    }
    json Replayer::Start(const std::string& a_path, double a_speed, bool a_force, const std::string& a_mode, const std::string& a_out) {
        return HostCall("replay_start", {{"path", a_path}, {"speed", a_speed}, {"force", a_force}, {"mode", a_mode}, {"out", a_out}});
    }
    json Replayer::Stop(const std::string& a_reason) { return HostCall("replay_stop", {{"reason", a_reason}}); }
    json Replayer::Status() const { return HostCall("replay_status"); }
}

namespace {
    std::atomic<int> g_handling{0};
}

extern "C" __declspec(dllexport) int ConduitLogic_Init(const ConduitHostApi* api) {
    if (!api || api->version != kConduitHostApiVersion || !api->skse) return 1;
    g_host = api;
    SKSE::Init(api->skse);
    auto sink = std::make_shared<HostSink>();
    auto log = std::make_shared<spdlog::logger>("logic", std::move(sink));
    log->set_level(spdlog::level::trace);   // the host's logger applies its own level
    spdlog::set_default_logger(std::move(log));
    SKSE::log::info("Conduit logic DLL initialised (host API v{})", api->version);
    return 0;
}

extern "C" __declspec(dllexport) const char* ConduitLogic_Handle(const char* requestLine) {
    thread_local std::string out;
    g_handling.fetch_add(1);
    try { out = Conduit::Protocol::HandleRequest(requestLine ? requestLine : ""); }
    catch (const std::exception& e) { out = json{{"id", ""}, {"success", false}, {"error", e.what()}}.dump() + "\n"; }
    catch (...) { out = json{{"id", ""}, {"success", false}, {"error", "unknown error in the logic DLL"}}.dump() + "\n"; }
    g_handling.fetch_sub(1);
    return out.c_str();
}

extern "C" __declspec(dllexport) void ConduitLogic_GameEvent(int kind) {
    switch (kind) {
        case Conduit::kLogicGameLoaded: Conduit::WorldManager::ForgetStartMarker(); break;
        case Conduit::kLogicNewGame:
            Conduit::WorldManager::ForgetStartMarker();
            Conduit::RefEdit::OnNewGame();
            break;
        case Conduit::kLogicMainMenu: Conduit::TestScene::OnLeaveGame(); Conduit::CameraAim::OnLeaveGame(); Conduit::RefEdit::OnMainMenu(); break;
        case Conduit::kLogicPreLoad: Conduit::TestScene::OnLeaveGame(); Conduit::CameraAim::OnLeaveGame(); Conduit::RefEdit::OnLeaveGame(); break;
        case Conduit::kLogicSave: Conduit::CameraAim::OnLeaveGame(); Conduit::RecordPreview::OnSave(); Conduit::RefEdit::OnSave(); break;
        case Conduit::kLogicLoadGameEvent: Conduit::ScriptStats::ClearBlocks(); break;
        default: break;
    }
}

// Everything that still points into this DLL's code from outside it. Unloading is safe only at busy == 0.
extern "C" __declspec(dllexport) const char* ConduitLogic_Busy() {
    thread_local std::string out;
    const int tasks = Conduit::TaskQueue::LiveTasks();
    const int papyrus = Conduit::PapyrusBridge::LiveCallbacks();
    const int walk = Conduit::NPCManager::WalkWatcherRunning() ? 1 : 0;
    const int blocks = Conduit::ScriptStats::BlockThreadRunning() ? 1 : 0;
    const int handling = g_handling.load();
    const int whereisit = Conduit::WhereIsIt::LiveThreads();  // C
    out = json{{"busy", tasks + papyrus + walk + blocks + handling + whereisit}, {"whereIsItThreads", whereisit}, {"queuedTasks", tasks}, {"papyrusCallbacks", papyrus},
               {"walkWatcher", walk}, {"scriptStatsThread", blocks}, {"handling", handling},
               {"retiredTextures", TextureReload::RetiredCount()}, {"logicBuild", __DATE__ " " __TIME__}}.dump();
    return out.c_str();
}

// Stop this DLL's own threads and release what it holds. The host calls it with no request in flight, then waits
// for Busy to reach 0 before FreeLibrary.
extern "C" __declspec(dllexport) void ConduitLogic_Shutdown() {
    SKSE::log::info("Conduit logic DLL shutting down");
    Conduit::NPCManager::StopWalkWatcher(3000);
    Conduit::ScriptStats::StopBlockThread(3000);
    try { Conduit::Performance::Abandon(); } catch (...) {}
    // previews whose originals only this copy knows go back first (record fields: )
    try {
        Conduit::TaskQueue::RunOnGameThread([]() {
            Conduit::TestScene::OnLeaveGame();
            Conduit::CameraAim::OnLeaveGame();
            Conduit::RecordPreview::Revert("all");
            Conduit::PathCheck::EditLink({{"op", "revert"}});
            Conduit::ScriptReload::Probe({{"off", true}});
            return json(TextureReload::ReleaseAll());
        }, 3000);
    } catch (...) {}
}
