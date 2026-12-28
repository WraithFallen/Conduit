// the HOST DLL's side of the bridge.
// - Loads Vahlok_ConduitLogic.dll from SKSE\Plugins\Vahlok_Conduit\ through a shadow copy in
//   %LOCALAPPDATA%\Vahlok\conduit-logic-shadow\ (so the deployed file can be overwritten while the game runs), and
//   swaps it live on `reload_logic`.
// - Defines Protocol::HandleRequest for PipeServer: answers reload_logic / logic_status itself, forwards the rest.
// - Serves the logic DLL's calls into host-owned systems (events, recorder, replayer, session counts).
// Unload rule: FreeLibrary only when the logic DLL reports busy == 0 (no queued task, Papyrus callback, thread or call
// still pointing into its code). If it does not drain, the old copy is LEFT LOADED (leaked) and the new one takes
// over: a leak is safe, an early unload is a crash.
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <nlohmann/json.hpp>

#include "HostApi.h"
#include "Helpers.h"
#include "EventSystem.h"
#include "Recorder.h"
#include "Replayer.h"
#include "EnbBridge.h"
#include "FrameTimes.h"
#include "Protocol.h"

#include <windows.h>   // after every CommonLibSSE include
#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {
    struct Logic {
        HMODULE module = nullptr;
        fs::path shadow;
        ConduitLogicInit_t init = nullptr;
        ConduitLogicHandle_t handle = nullptr;
        ConduitLogicGameEvent_t gameEvent = nullptr;
        ConduitLogicBusy_t busy = nullptr;
        ConduitLogicShutdown_t shutdown = nullptr;
        explicit operator bool() const { return module && init && handle && gameEvent && busy && shutdown; }
    };

    const SKSE::LoadInterface* g_skse = nullptr;
    std::shared_mutex g_logicMx;          // shared: a forwarded call; unique: a swap
    std::mutex g_reloadMx;                // one reload at a time
    Logic g_logic;
    std::string g_lastError;
    int g_generation = 0;
    int g_leaked = 0;
    std::uint64_t g_loadedWriteTime = 0;

    std::string Response(const std::string& id, bool ok, const json& data, const std::string& error = "") {
        json r{{"id", id}, {"success", ok}};
        if (ok) r["data"] = data; else r["error"] = error;
        return r.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    }

    fs::path HostDir() {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&HostDir), &self);
        wchar_t buf[MAX_PATH * 2]{};
        GetModuleFileNameW(self, buf, static_cast<DWORD>(std::size(buf)));
        return fs::path(buf).parent_path();
    }
    fs::path LogicSource() { return HostDir() / L"Vahlok_Conduit" / L"Vahlok_ConduitLogic.dll"; }

    fs::path ShadowRoot() {
        wchar_t* local = nullptr;
        size_t n = 0;
        fs::path root = (_wdupenv_s(&local, &n, L"LOCALAPPDATA") == 0 && local) ? fs::path(local) : fs::temp_directory_path();
        free(local);
        return root / L"Vahlok" / L"conduit-logic-shadow";
    }

    // Old shadow folders of earlier processes: a folder whose DLL is still loaded refuses deletion and is kept.
    void CleanShadows() {
        std::error_code ec;
        const auto mine = std::to_wstring(GetCurrentProcessId()) + L"-";
        for (auto& d : fs::directory_iterator(ShadowRoot(), ec)) {
            if (d.path().filename().wstring().rfind(mine, 0) == 0) continue;
            fs::remove_all(d.path(), ec);
        }
    }

    std::uint64_t WriteTime(const fs::path& p) {
        std::error_code ec;
        auto t = fs::last_write_time(p, ec);
        return ec ? 0 : static_cast<std::uint64_t>(t.time_since_epoch().count());
    }

    Logic LoadFresh(std::string& error) {
        Logic l;
        const auto src = LogicSource();
        std::error_code ec;
        if (!fs::exists(src, ec)) { error = "logic DLL not found: " + src.string(); return l; }
        const auto dir = ShadowRoot() / (std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++g_generation));
        fs::create_directories(dir, ec);
        l.shadow = dir / src.filename();
        if (!fs::copy_file(src, l.shadow, fs::copy_options::overwrite_existing, ec)) {
            error = "shadow copy failed: " + ec.message();
            return l;
        }
        auto pdb = src; pdb.replace_extension(L".pdb");
        if (fs::exists(pdb, ec)) fs::copy_file(pdb, dir / pdb.filename(), fs::copy_options::overwrite_existing, ec);
        l.module = LoadLibraryW(l.shadow.c_str());
        if (!l.module) { error = "LoadLibrary failed, Win32 error " + std::to_string(GetLastError()); return l; }
        l.init = reinterpret_cast<ConduitLogicInit_t>(GetProcAddress(l.module, "ConduitLogic_Init"));
        l.handle = reinterpret_cast<ConduitLogicHandle_t>(GetProcAddress(l.module, "ConduitLogic_Handle"));
        l.gameEvent = reinterpret_cast<ConduitLogicGameEvent_t>(GetProcAddress(l.module, "ConduitLogic_GameEvent"));
        l.busy = reinterpret_cast<ConduitLogicBusy_t>(GetProcAddress(l.module, "ConduitLogic_Busy"));
        l.shutdown = reinterpret_cast<ConduitLogicShutdown_t>(GetProcAddress(l.module, "ConduitLogic_Shutdown"));
        if (!l) {
            error = "logic DLL is missing an export";
            FreeLibrary(l.module);   // nothing of it ran yet
            l = {};
        }
        g_loadedWriteTime = WriteTime(src);
        return l;
    }

    json BusyOf(const Logic& l) {
        if (!l) return json{{"busy", 0}};
        const char* b = l.busy();
        json j = json::parse(b ? b : "{}", nullptr, false);
        return j.is_object() ? j : json{{"busy", -1}};
    }

    bool WaitIdle(const Logic& l, int timeoutMs, json& last) {
        for (int waited = 0;; waited += 50) {
            last = BusyOf(l);
            if (last.value("busy", -1) == 0) return true;
            if (waited >= timeoutMs) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    // ---- the API the logic DLL calls
    void ApiLog(int level, const char* message) {
        spdlog::default_logger()->log(static_cast<spdlog::level::level_enum>(level), "[logic] {}", message ? message : "");
    }

    const char* ApiCall(const char* name, const char* argsJson) {
        thread_local std::string out;
        try {
            const std::string n = name ? name : "";
            const json a = json::parse(argsJson ? argsJson : "{}", nullptr, false);
            auto& ev = Conduit::EventSystem::GetSingleton();
            json r;
            if (n == "events_drain") r = ev.DrainEvents();
            else if (n == "events_muted") r = ev.GetMutedSummary();
            else if (n == "events_dropped") r = ev.TakeDropped();
            else if (n == "events_wait_for")
                r = ev.WaitFor(a.value("type", std::string()), a.value("match", json::object()), a.value("since", std::uint64_t{0}),
                               a.value("timeoutMs", 10000));
            else if (n == "loading_state") r = Conduit::EventSystem::LoadingState();
            else if (n == "record_start")
                r = Conduit::Recorder::Get().Start(a.value("path", std::string()), a.value("interval", 0), a.value("maxMinutes", 0),
                                                   a.value("entrySave", std::string()));
            else if (n == "record_stop") r = Conduit::Recorder::Get().Stop(a.value("reason", std::string("stopped")));
            else if (n == "record_status") r = Conduit::Recorder::Get().Status();
            else if (n == "replay_start")
                r = Conduit::Replayer::Get().Start(a.value("path", std::string()), a.value("speed", 1.0), a.value("force", false),
                                                   a.value("mode", std::string("pose")), a.value("out", std::string()));
            else if (n == "replay_stop") r = Conduit::Replayer::Get().Stop(a.value("reason", std::string("stopped")));
            else if (n == "replay_status") r = Conduit::Replayer::Get().Status();
            else if (n == "frames_start") r = Conduit::FrameTimes::Start(a);
            else if (n == "frames_state") r = Conduit::FrameTimes::State();
            else if (n == "frames_stop") r = Conduit::FrameTimes::Stop();
            else if (n == "enb_get") r = Conduit::EnbBridge::Get(a);
            else if (n == "enb_set") r = Conduit::EnbBridge::Set(a);
            else if (n == "enb_changes") r = Conduit::EnbBridge::Changes();
            else if (n == "enb_revert") r = Conduit::EnbBridge::Revert(a);
            else r = json{{"__hostError", "unknown host service: " + n}};
            out = r.dump(-1, ' ', false, json::error_handler_t::replace);
        } catch (const std::exception& e) {
            out = json{{"__hostError", e.what()}}.dump();
        }
        return out.c_str();
    }

    std::uint64_t ApiSeq() { return Conduit::EventSystem::GetSingleton().CurrentSeq(); }
    int ApiLoading() { return Conduit::EventSystem::LoadingScreenActive() ? 1 : 0; }
    int ApiLoads() { return Conduit::EventSystem::GameLoads(); }
    int ApiStarted() { return Conduit::Helpers::Session().started; }
    int ApiStale() { return Conduit::Helpers::Session().staleNewGame ? 1 : 0; }

    ConduitHostApi g_api{};

    bool InitLogic(Logic& l, std::string& error) {
        g_api = {kConduitHostApiVersion, g_skse, &ApiLog, &ApiCall, &ApiSeq, &ApiLoading, &ApiLoads, &ApiStarted, &ApiStale};
        const int rc = l.init(&g_api);
        if (rc != 0) { error = "ConduitLogic_Init returned " + std::to_string(rc); return false; }
        return true;
    }

    json Status() {
        std::shared_lock lk(g_logicMx);
        const auto src = LogicSource();
        return json{{"loaded", static_cast<bool>(g_logic)}, {"generation", g_generation}, {"shadow", g_logic.shadow.string()},
                    {"source", src.string()}, {"sourceChanged", WriteTime(src) != g_loadedWriteTime},
                    {"leakedCopies", g_leaked}, {"lastError", g_lastError}, {"busy", BusyOf(g_logic)}};
    }

    json Reload() {
        std::scoped_lock serial(g_reloadMx);
        if (Conduit::EventSystem::LoadingScreenActive())
            throw std::runtime_error("refused: a loading screen is up; reload when the game is in play or at the menu");
        std::string err;
        Logic fresh = LoadFresh(err);
        if (!fresh) { g_lastError = err; throw std::runtime_error("new logic DLL not loaded (the old one keeps running): " + err); }

        json out;
        std::unique_lock lk(g_logicMx);   // waits for every forwarded call to return, holds new ones
        if (g_logic) {
            g_logic.shutdown();
            json busy;
            const bool idle = WaitIdle(g_logic, 10000, busy);
            out["oldBusyAtUnload"] = busy;
            if (idle) {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));   // let the last task's epilogue return
                FreeLibrary(g_logic.module);
                out["oldUnloaded"] = true;
            } else {
                ++g_leaked;   // safe: its code stays mapped for whatever still points into it
                out["oldUnloaded"] = false;
                SKSE::log::warn("reload_logic: the old logic DLL did not drain ({}); left loaded", busy.dump());
            }
        }
        g_logic = {};
        if (!InitLogic(fresh, err)) {
            g_lastError = err;
            throw std::runtime_error("new logic DLL failed to initialise: " + err + " (Conduit has no logic now: fix and reload)");
        }
        g_logic = fresh;
        g_lastError.clear();
        out["generation"] = g_generation;
        out["shadow"] = g_logic.shadow.string();
        SKSE::log::info("reload_logic: generation {} loaded from {}", g_generation, g_logic.shadow.string());
        return out;
    }
}

namespace {
    // boot crash CommonLib's SKSE::Init calls GetPluginHandle, and SKSE deliberately writes to
    // address 0 (0xDEADBEEF) when that is called after plugin loading. The logic DLL therefore gets a COPY of SKSE's
    // load interface whose GetPluginHandle / GetReleaseIndex return the values the host saved during its own load;
    // QueryInterface is SKSE's own and works at any time.
    SKSE::detail::SKSEInterface g_proxy{};
    SKSE::PluginHandle g_handle = 0;
    std::uint32_t g_release = 0;
    SKSE::PluginHandle ProxyHandle() { return g_handle; }
    std::uint32_t ProxyRelease() { return g_release; }
}

namespace Conduit::HostLogic {
    // Called from SKSEPluginLoad, AFTER SKSE::Init, while SKSE still answers GetPluginHandle.
    void SetSkse(const SKSE::LoadInterface* a_skse) {
        g_proxy = *reinterpret_cast<const SKSE::detail::SKSEInterface*>(a_skse);
        g_handle = SKSE::GetPluginHandle();
        g_release = SKSE::GetReleaseIndex();
        g_proxy.GetPluginHandle = &ProxyHandle;
        g_proxy.GetReleaseIndex = &ProxyRelease;
        g_skse = reinterpret_cast<const SKSE::LoadInterface*>(&g_proxy);
    }

    void LoadAtStartup() {
        CleanShadows();
        std::string err;
        Logic l = LoadFresh(err);
        if (l && InitLogic(l, err)) {
            std::unique_lock lk(g_logicMx);
            g_logic = l;
            SKSE::log::info("Conduit logic DLL loaded (generation {}) from {}", g_generation, l.shadow.string());
            return;
        }
        g_lastError = err;
        SKSE::log::error("Conduit logic DLL NOT loaded: {}. Only reload_logic / logic_status answer.", err);
    }

    // Host code (Main's SKSE messages, EventSystem's load sink) tells the logic DLL about game events. The game thread
    // must never wait on a reload (the reload waits for game-thread tasks), so a busy lock just skips: a fresh logic
    // DLL has already reset what these calls reset.
    void GameEvent(int kind) {
        std::shared_lock lk(g_logicMx, std::try_to_lock);
        if (lk.owns_lock() && g_logic) g_logic.gameEvent(kind);
    }
}

// The host's own callers of logic functions, re-pointed through the bridge.
namespace Conduit::WorldManager { void ForgetStartMarker() { HostLogic::GameEvent(kLogicGameLoaded); } }
namespace Conduit::ScriptStats { void ClearBlocks() { HostLogic::GameEvent(kLogicLoadGameEvent); } }

namespace Conduit::Protocol {
    std::string HandleRequest(const std::string& requestLine) {
        json req = json::parse(requestLine, nullptr, false);
        // value() THROWS when the key holds another type; uncaught on this thread that ended the game with no crash log
        // (0xC0000409, met with a request whose "action" was an object)
        const auto text = [&req](const char* key) {
            const auto it = req.is_object() ? req.find(key) : req.end();
            return req.is_object() && it != req.end() && it->is_string() ? it->get<std::string>() : std::string();
        };
        const std::string id = text("id"), action = text("action");
        try {
            if (action == "logic_status") return Response(id, true, Status());
            if (action == "reload_logic") return Response(id, true, Reload());
        } catch (const std::exception& e) {
            return Response(id, false, {}, e.what());
        }
        std::shared_lock lk(g_logicMx);
        if (!g_logic)
            return Response(id, false, {}, "Conduit's logic DLL is not loaded (" + g_lastError + "). Deploy it and call reload_logic.");
        const char* r = g_logic.handle(requestLine.c_str());
        return std::string(r ? r : "");
    }
}
