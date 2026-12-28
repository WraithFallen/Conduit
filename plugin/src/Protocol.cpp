#include "Protocol.h"
#include "EventSystem.h"
#include "GameInterface.h"
#include "TaskQueue.h"
#include "Clock.h"
#include "Recorder.h"
#include "CameraAim.h"
#include "ConditionCheck.h"
#include "MenuControl.h"
#include "Watch.h"
#include "McmBackup.h"
#include "TestScene.h"
#include "Performance.h"
#include "ActorEdit.h"
#include "StoryEvent.h"
#include "MeshInspect.h"
#include "PathCheck.h"
#include "RecordPreview.h"
#include "RefEdit.h"
#include "Replayer.h"
#include "ScriptStats.h"
#include "UIManager.h"
#include "UtilityManager.h"
#include "InventoryManager.h"
#include "Integrations.h"
#include "TextureReload.h"
#include "ScriptReload.h"
#include "WhereIsIt.h"

#include <SKSE/SKSE.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <functional>
#include <optional>
#include <unordered_map>

namespace Conduit { nlohmann::json HostService(const char* name, const nlohmann::json& args); }   // LogicSide.cpp

// what a measurement was taken of. Two samples only compare when these agree.
nlohmann::json Conduit::Performance::Scene() {
    json r = TaskQueue::RunOnGameThread([]() {
        json out = json::object();
        const auto* player = RE::PlayerCharacter::GetSingleton();
        const auto* cell = player ? player->GetParentCell() : nullptr;
        if (cell) {
            const char* id = cell->GetFormEditorID();
            out["cell"] = id && *id ? id : cell->GetName();
            const auto p = player->GetPosition();
            out["pos"] = {std::round(p.x), std::round(p.y), std::round(p.z)};
            out["facing"] = std::round(player->GetAngleZ() * 57.29578f);
        }
        if (const auto* cal = RE::Calendar::GetSingleton()) out["hour"] = std::round(cal->GetHour() * 10) / 10.0;
        if (const auto* sky = RE::Sky::GetSingleton(); sky && sky->currentWeather && cell && !cell->IsInteriorCell()) {
            const char* w = sky->currentWeather->GetFormEditorID();
            out["weather"] = w && *w ? std::string(w) : std::format("{:08X}", sky->currentWeather->GetFormID());
        }
        if (auto* ui = RE::UI::GetSingleton()) {
            out["paused"] = ui->GameIsPaused();
            out["mainMenu"] = ui->IsMenuOpen(RE::MainMenu::MENU_NAME);
        }
        return out;
    }, 5000);
    return r;
}

namespace Conduit::Protocol {

    using Handler = std::function<std::string(const std::string& id, const json& params)>;

    static json MakeResponse(const std::string& id, bool success, const json& data, const std::string& error = "") {
        json response;
        response["id"] = id;
        response["success"] = success;
        if (success) {
            response["data"] = data;
        } else {
            response["error"] = error;
        }
        return response;
    }

    // ==================== Safety Gating ====================
    //
    // State-changing actions are classified into tiers and gated against the game
    // safety state (loading / kill-move / saving) before dispatch:
    //   SAVE_LOAD  — save/load/teleport/quest-flow: ALWAYS enforced (corruption /
    //                lost-progress risk).
    //   ARBITRARY  — execute_command / call_papyrus_function: ALWAYS enforced.
    //   DURABLE    — inventory/stats/perks/etc. that persist in the save: enforced
    //                only when the runtime policy flag is on (default OFF — the
    //                /conduit protocol already mitigates procedurally). Toggle via
    //                the `set_safety_policy` action {enforceDurable: bool}.
    //   (anything else is ungated.)
    // A blocked action returns an error and is NOT dispatched; the caller can force
    // it by passing params.override_safety = true.

    enum class SafetyTier { Ungated, Durable, SaveLoad, Arbitrary };

    static std::atomic<bool> g_enforceDurable{false};

    static SafetyTier ClassifyAction(const std::string& action) {
        static const std::unordered_map<std::string, SafetyTier> tiers = {
            // SAVE / LOAD — always enforced
            {"save_game", SafetyTier::SaveLoad},
            {"load_save", SafetyTier::SaveLoad},
            {"load_most_recent_save", SafetyTier::SaveLoad},
            {"teleport", SafetyTier::SaveLoad},
            {"teleport_back", SafetyTier::SaveLoad},
            {"place_at_player", SafetyTier::SaveLoad},  // no placement in menus or loading
            {"edit_navmesh_link", SafetyTier::SaveLoad},   // in memory, gone when the area unloads
            {"probe_script", SafetyTier::Durable},
            {"reload_script", SafetyTier::Durable},   // links a script class again from its file
            {"reload_texture", SafetyTier::SaveLoad},   // renderer swap, never during a load
            {"set_quest_stage", SafetyTier::SaveLoad},
            {"start_quest", SafetyTier::SaveLoad},
            {"stop_quest", SafetyTier::SaveLoad},
            {"complete_quest", SafetyTier::SaveLoad},
            // ARBITRARY — open-ended execution, always enforced
            {"execute_command", SafetyTier::Arbitrary},
            {"call_papyrus_function", SafetyTier::Arbitrary},
            {"unregister_updates", SafetyTier::Arbitrary},   // StopRunaway edits the VM registrations
            {"block_updates", SafetyTier::Arbitrary},
            // DURABLE MUTATION — enforced only when policy enables it
            {"add_item", SafetyTier::Durable},
            {"remove_item", SafetyTier::Durable},
            {"set_actor_value", SafetyTier::Durable},
            {"set_actor_value_on", SafetyTier::Durable},
            {"set_relationship_rank", SafetyTier::Durable},
            {"add_spell", SafetyTier::Durable},
            {"remove_spell", SafetyTier::Durable},
            {"add_perk", SafetyTier::Durable},
            {"remove_perk", SafetyTier::Durable},
            {"equip_item", SafetyTier::Durable},
            {"unequip_item", SafetyTier::Durable},
            {"unlock_shout", SafetyTier::Durable},
            {"kill_actor", SafetyTier::Durable},
            {"set_level", SafetyTier::Durable},
            {"clear_bounty", SafetyTier::Durable},
            {"lock_door", SafetyTier::Durable},
            {"unlock_door", SafetyTier::Durable},
            {"disable_ref", SafetyTier::Durable},
            {"enable_ref", SafetyTier::Durable},
            {"delete_ref", SafetyTier::Durable},
            {"move_to_npc", SafetyTier::Durable},
            {"move_actor_to", SafetyTier::Durable},
            {"equip_items", SafetyTier::Durable},
            {"preview_record_fields", SafetyTier::Durable}, // writes a base record in memory (session only)
            {"revert_record_preview", SafetyTier::Durable},
            {"edit_ref", SafetyTier::Durable},              // moves a placed object (kept out of the save)
            {"change_ref_edits", SafetyTier::Durable},      // revert / reapply; the read-only list is ref_edits
            {"set_scene", SafetyTier::SaveLoad},            // moves the player, can set a quest stage
            {"press_key", SafetyTier::Durable},             // what the player can do, these can do
            {"select_menu_item", SafetyTier::Durable},
            {"dialogue", SafetyTier::Durable},
            {"watch_action", SafetyTier::Arbitrary},   // it can run console commands
            {"change_actor", SafetyTier::Durable},
            {"control_quest", SafetyTier::SaveLoad},
            {"start_story_quest", SafetyTier::SaveLoad},
            {"answer_message_box", SafetyTier::Durable},   // a button can start quests or spend things
            {"crash_test", SafetyTier::Arbitrary},          // faults on purpose, only from a safe state
            {"quit_game", SafetyTier::Ungated},             // listed on purpose: quitting is allowed from any
                                                            // state, and the handler needs confirm:"quit"
            {"set_game_time", SafetyTier::Durable},
            {"set_weather", SafetyTier::Durable},
            {"discover_all_map_markers", SafetyTier::Durable},  // tmm 1 — permanently reveals markers
            // Intentionally NOT gated (reversible runtime toggles, harmless in any
            // state): toggle_god_mode, toggle_immortal_mode, toggle_collision.
            // Also ungated: transient effects (show_notification, play/stop_music,
            // play/stop_idle) and all read-only get_* actions.
            // MAINTENANCE: any NEW action that persists in the save or executes
            // arbitrary code MUST be added here — unlisted actions are Ungated.
        };
        auto it = tiers.find(action);
        return it != tiers.end() ? it->second : SafetyTier::Ungated;
    }

    // Returns a ready-to-send block response if the action must be refused;
    // std::nullopt to let it proceed.
    static std::optional<std::string> CheckSafetyGate(const std::string& id,
            const std::string& action, const json& params) {
        SafetyTier tier = ClassifyAction(action);
        bool enforced = (tier == SafetyTier::SaveLoad) || (tier == SafetyTier::Arbitrary) ||
                        (tier == SafetyTier::Durable && g_enforceDurable.load());
        if (!enforced) return std::nullopt;

        // Explicit caller override
        if (params.value("override_safety", false)) {
            SKSE::log::warn("Action '{}' proceeding despite safety gate (override_safety=true)", action);
            return std::nullopt;
        }

        // a loading screen blocks at once (the game thread would not answer for 2 s)
        if (EventSystem::LoadingScreenActive()) {
            return MakeResponse(id, false, {},
                "Blocked (" + action + "): a loading screen is up. Retry when loaded, or pass params.override_safety=true to force.").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        }

        // Evaluate game safety on the game thread (short timeout so the gate itself
        // never hangs the 5s work budget). A timeout means the game thread is not
        // pumping — i.e. loading — which we treat as unsafe.
        try {
            json safety = TaskQueue::RunOnGameThread([]() { return GameInterface::GetGameSafety(); }, 2000);
            if (safety.value("safe", false)) return std::nullopt;  // safe — allow
            std::string warning = safety.value("warning", "game is in an unsafe state");
            return MakeResponse(id, false, {},
                "Blocked (" + action + "): " + warning +
                ". Retry when safe, or pass params.override_safety=true to force.").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        } catch (...) {
            return MakeResponse(id, false, {},
                "Blocked (" + action + "): game is busy or loading (safety check timed out). "
                "Retry when loaded, or pass params.override_safety=true to force.").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        }
    }

    // Helper: wrap a no-arg game thread call
    static std::string GameThread(const std::string& id, std::function<json()> fn) {
        auto result = TaskQueue::RunOnGameThread(std::move(fn));
        if (result.contains("error")) {
            return MakeResponse(id, false, {}, result["error"].get<std::string>()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        }
        return MakeResponse(id, true, result).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    }

    // Helper: require a string param, then run on game thread
    static std::string RequireStr(const std::string& id, const json& params,
        const char* paramName, std::function<json(const std::string&)> fn) {
        std::string val = params.value(paramName, "");
        if (val.empty()) return MakeResponse(id, false, {}, std::string("Missing '") + paramName + "' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        return GameThread(id, [fn, val]() { return fn(val); });
    }

    static std::unordered_map<std::string, Handler>& BuildRegistry();

    // with one thread per pipe client, two first requests could race the old `static bool initialized`
    // check and build (or read) the map concurrently. A function-local static reference is initialised exactly once,
    // and other threads wait for it (C++11 magic statics).
    static std::unordered_map<std::string, Handler>& GetRegistry() {
        static std::unordered_map<std::string, Handler>& registry = BuildRegistry();
        return registry;
    }

    static std::unordered_map<std::string, Handler>& BuildRegistry() {
        static std::unordered_map<std::string, Handler> registry;

        // === Direct handlers (no game thread) ===

        // StackReport resets its history when gameLoads changes; upstream's ping carries it, ours was empty
        // other plugins' live counters through their own interfaces. Memory reads only, so it runs on
        // the pipe thread and answers during a loading screen too.
        registry["get_fix_counters"] = [](const std::string& id, const json&) {
            return MakeResponse(id, true, Integrations::GetFixCounters()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };

        // SkyPatcher: {"formIds": ["<FormID>", ...]}
        registry["read_record_fields"] = [](const std::string& id, const json& params) {
            const json ids = params.value("formIds", json::array());
            return GameThread(id, [ids]() { return Integrations::ReadRecordFields(ids); });
        };

        // {"formId": "<FormID>", "fields": {"damage": 20, ...}} / {"formId": "<FormID>" | "all"}
        registry["preview_record_fields"] = [](const std::string& id, const json& params) {
            const std::string fid = params.value("formId", std::string());
            const json fields = params.value("fields", json::object());
            return GameThread(id, [fid, fields]() { return RecordPreview::Set(fid, fields); });
        };
        // ENB settings; served by the host DLL on this pipe thread (a set waits for ENB's next frame)
        registry["enb"] = [](const std::string& id, const json& params) {
            const std::string op = params.value("op", std::string());
            if (op != "get" && op != "set" && op != "changes" && op != "revert") return MakeResponse(id, false, {}, "op must be get, set, changes or revert").dump() + "\n";
            // ENB files a shader's settings under NO file name, category = the shader in capitals; callers say enbeffect.fx
            json items = params.value("items", json::array());
            auto cased = [](std::string s, int (*f)(int)) { for (auto& c : s) c = static_cast<char>(f(static_cast<unsigned char>(c))); return s; };
            for (auto& i : items) {
                const auto file = i.is_object() ? cased(i.value("file", std::string("enbseries.ini")), ::tolower) : std::string();
                if (!file.ends_with(".fx")) continue;
                i["category"] = cased(file, ::toupper);
                i["file"] = "";
            }
            json r = HostService(("enb_" + op).c_str(), items);
            for (const char* list : { "settings", "changes" })
                if (r.contains(list))
                    for (auto& row : r[list]) if (row.value("file", std::string("x")).empty()) row["file"] = cased(row.value("category", std::string()), ::tolower);
            if (r.contains("error")) return MakeResponse(id, false, {}, r["error"].get<std::string>()).dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
            return MakeResponse(id, true, r).dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
        };

        // live object placement (RefEdit.cpp)
        registry["edit_ref"] = [](const std::string& id, const json& params) {
            const std::string refId = params.value("refId", std::string());
            if (refId.empty()) return MakeResponse(id, false, {}, "Missing 'refId' parameter").dump() + "\n";
            return GameThread(id, [refId, params]() { return RefEdit::Edit(refId, params); });
        };
        registry["ref_edits"] = [](const std::string& id, const json& params) {
            const std::string refId = params.value("refId", std::string());
            return GameThread(id, [refId]() { return RefEdit::Edits("list", refId); });
        };
        registry["change_ref_edits"] = [](const std::string& id, const json& params) {
            const std::string refId = params.value("refId", std::string());
            const std::string action = params.value("action", std::string());
            if (action == "list" || action.empty()) return MakeResponse(id, false, {}, "action must be revert or reapply").dump() + "\n";
            return GameThread(id, [action, refId]() { return RefEdit::Edits(action, refId); });
        };
        registry["revert_record_preview"] = [](const std::string& id, const json& params) {
            const std::string fid = params.value("formId", std::string("all"));
            return GameThread(id, [fid]() { return RecordPreview::Revert(fid); });
        };

        // {"value": "<FormID>", "npcs": ["<NPC base FormID>", ...]}
        registry["check_distribution"] = [](const std::string& id, const json& params) {
            const std::string value = params.value("value", std::string());
            const json npcs = params.value("npcs", json::array());
            if (value.empty()) return MakeResponse(id, false, {}, "Missing 'value' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [value, npcs]() { return Integrations::CheckDistribution(value, npcs); });
        };

        registry["ping"] = [](const std::string& id, const json&) {
            json screen;
            try { screen = HostService("loading_state", json::object()); } catch (const std::exception&) {}   // an older host
            return MakeResponse(id, true, {{"gameLoads", EventSystem::GameLoads()}, {"screen", screen}}).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };

        // Safety policy control — toggles whether the DURABLE-mutation tier is
        // gated. SAVE/LOAD and ARBITRARY are always gated regardless. Not itself gated.
        registry["set_safety_policy"] = [](const std::string& id, const json& params) {
            if (params.contains("enforceDurable")) {
                g_enforceDurable.store(params.value("enforceDurable", false));
            }
            json result;
            result["enforceDurable"] = g_enforceDurable.load();
            result["note"] = "SAVE/LOAD and ARBITRARY actions are always gated; "
                             "this toggles the DURABLE-mutation tier only.";
            return MakeResponse(id, true, result).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };

        registry["poll_events"] = [](const std::string& id, const json& params) {
            auto events = EventSystem::GetSingleton().DrainEvents();
            auto includeTypes = params.value("eventTypes", json::array());
            auto excludeTypes = params.value("excludeTypes", json::array());

            json arr = json::array();
            for (auto& e : events) {
                std::string eventType = e.value("event", "");
                if (!includeTypes.empty()) {
                    bool found = false;
                    for (auto& t : includeTypes) {
                        if (t.get<std::string>() == eventType) { found = true; break; }
                    }
                    if (!found) continue;
                }
                if (!excludeTypes.empty()) {
                    bool excluded = false;
                    for (auto& t : excludeTypes) {
                        if (t.get<std::string>() == eventType) { excluded = true; break; }
                    }
                    if (excluded) continue;
                }
                arr.push_back(e);
            }

            // Include muted event summary
            auto mutedSummary = EventSystem::GetSingleton().GetMutedSummary();
            json result;
            result["events"] = arr;
            result["count"] = arr.size();
            auto dropped = EventSystem::GetSingleton().TakeDropped();   // queue overflow is reported, not silent
            result["dropped"] = dropped["dropped"];
            result["droppedTotal"] = dropped["droppedTotal"];
            result["seq"] = EventSystem::GetSingleton().CurrentSeq();
            result["mutedTotal"] = mutedSummary.value("mutedTotal", 0);
            if (mutedSummary.contains("muted") && !mutedSummary["muted"].empty()) {
                result["muted"] = mutedSummary["muted"];
            }
            return MakeResponse(id, true, result).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };

        // block until something happens, instead of sleep-and-poll.
        //   mode "event" (default): an event of `event` type whose data fields equal `match`, newer than `sinceSeq`
        //     (pass the `clock.seqStart` of the command that should cause it, so an event that fired before this call
        //     started is still found). Sees muted events too (cell_loaded, object_loaded, menu, load_game...).
        //   mode "safe": poll game safety every 100 ms until safe (loading done, no kill move, not saving).
        // timeoutMs default 10000, clamped 50..60000. The pipe serves one request at a time, so this blocks other
        // commands for at most timeoutMs. Never an error on timeout: {matched:false} says what happened.
        registry["wait_for"] = [](const std::string& id, const json& params) {
            int timeoutMs = params.value("timeoutMs", 10000);
            // 300 s, so a slow modded load (the recipe asks for 120 s) is not cut at 60
            timeoutMs = timeoutMs < 50 ? 50 : (timeoutMs > 300000 ? 300000 : timeoutMs);
            const std::string mode = params.value("mode", std::string("event"));
            if (mode == "safe") {
                const auto t0 = std::chrono::steady_clock::now();
                const auto deadline = t0 + std::chrono::milliseconds(timeoutMs);
                json last;
                // every wait (the game-thread check and the sleep) is cut to the time left
                const auto left = [&deadline]() {
                    return std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - std::chrono::steady_clock::now()).count();
                };
                while (true) {
                    const auto budget = left();
                    if (budget <= 0) break;
                    try {
                        last = TaskQueue::RunOnGameThread([]() { return GameInterface::GetGameSafety(); },
                                                          static_cast<int>(budget < 1000 ? budget : 1000));
                        if (last.value("safe", false)) break;
                    } catch (...) {
                        last = {{"safe", false}, {"warning", "game thread not pumping (loading?)"}};
                    }
                    const auto rest = left();
                    if (rest <= 0) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(rest < 100 ? rest : 100));
                }
                const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                return MakeResponse(id, true, {{"matched", last.value("safe", false)}, {"safety", last},
                                               {"waitedMs", waited}}).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            }
            if (mode != "event") {
                return MakeResponse(id, false, {}, "Unknown wait_for mode: " + mode + " (event | safe)").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            }
            const std::string type = params.value("event", std::string());
            if (type.empty()) {
                return MakeResponse(id, false, {}, "Missing 'event' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            }
            json match = params.value("match", json::object());
            if (!match.is_object()) {
                return MakeResponse(id, false, {}, "'match' must be an object of data fields").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            }
            std::uint64_t since = 0;
            if (params.contains("sinceSeq") && params["sinceSeq"].is_number_unsigned()) {
                since = params["sinceSeq"].get<std::uint64_t>();
            } else {
                since = EventSystem::GetSingleton().CurrentSeq();   // default: only events after this call starts
            }
            json r = EventSystem::GetSingleton().WaitFor(type, match, since, timeoutMs);
            return MakeResponse(id, true, r).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };

        // the Vahlok Recorder (read-only). Start reads the player/camera/scene for the entry manifest, so
        // it runs on the game thread; stop and status do not touch game state.
        registry["record_start"] = [](const std::string& id, const json& params) {
            std::string path = params.value("path", std::string());
            int interval = params.value("intervalMs", 50);
            interval = interval < 10 ? 10 : (interval > 1000 ? 1000 : interval);
            int maxMin = params.value("maxMinutes", 30);
            maxMin = maxMin < 1 ? 1 : (maxMin > 120 ? 120 : maxMin);
            std::string entrySave = params.value("entrySave", std::string());
            return GameThread(id, [path, interval, maxMin, entrySave]() {
                return Recorder::Get().Start(path, interval, maxMin, entrySave);
            });
        };
        registry["record_stop"] = [](const std::string& id, const json&) {
            return MakeResponse(id, true, Recorder::Get().Stop("record_stop")).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };
        registry["record_status"] = [](const std::string& id, const json&) {
            return MakeResponse(id, true, Recorder::Get().Status()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };
        // pose-only replay. Start reads the file here (pipe thread) and preflights on the game thread
        // itself; it WRITES player position/rotation and disables movement+looking controls until it stops.
        registry["replay_start"] = [](const std::string& id, const json& params) {
            const std::string path = params.value("path", std::string());
            if (path.empty()) return MakeResponse(id, false, json(), "path is required").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            double speed = params.value("speed", 1.0);
            speed = speed < 0.25 ? 0.25 : (speed > 4.0 ? 4.0 : speed);
            json r = Replayer::Get().Start(path, speed, params.value("force", false),
                                           params.value("mode", std::string("pose")),
                                           params.value("out", std::string()));   // the caller's pack
            const bool ok = !r.contains("error");
            return MakeResponse(id, ok, r, ok ? "" : r["error"].get<std::string>()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };
        registry["replay_stop"] = [](const std::string& id, const json&) {
            return MakeResponse(id, true, Replayer::Get().Stop("replay_stop")).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };
        registry["replay_status"] = [](const std::string& id, const json&) {
            return MakeResponse(id, true, Replayer::Get().Status()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };

        registry["save_game"] = [](const std::string& id, const json& params) {
            std::string saveName = params.value("saveName", "MCPSave");
            TaskQueue::Post([saveName]() {   // counted
                GameInterface::SaveGame(saveName);
            });
            return MakeResponse(id, true, {{"saving", true}, {"saveName", saveName}}).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };

        // === No-param game thread handlers ===

        auto noParam = [&](const char* name, std::function<json()> fn) {
            registry[name] = [fn](const std::string& id, const json&) {
                return GameThread(id, fn);
            };
        };

        noParam("get_player_info", []() { return GameInterface::GetPlayerInfo(); });

        registry["get_inventory"] = [](const std::string& id, const json& params) {
            std::string refId = params.value("refId", "");
            return GameThread(id, [refId]() { return GameInterface::GetInventory(refId); });
        };
        noParam("get_gold_count", []() { return GameInterface::GetGoldCount(); });
        noParam("get_active_effects", []() { return GameInterface::GetActiveEffects(); });
        noParam("get_equipped_items", []() { return GameInterface::GetEquippedItems(); });
        noParam("get_known_spells", []() { return GameInterface::GetKnownSpells(); });
        noParam("get_known_shouts", []() { return GameInterface::GetKnownShouts(); });
        noParam("get_skill_levels", []() { return GameInterface::GetSkillLevels(); });
        noParam("get_perks", []() { return GameInterface::GetPerks(); });
        noParam("get_appearance", []() { return GameInterface::GetAppearance(); });
        noParam("get_favorites", []() { return GameInterface::GetFavorites(); });
        noParam("get_character_blueprint", []() { return GameInterface::GetCharacterBlueprint(); });
        noParam("is_in_combat", []() { return GameInterface::IsInCombat(); });
        noParam("get_quest_info", []() { return GameInterface::GetQuestInfo(); });
        noParam("get_quest_items", []() { return GameInterface::GetQuestItems(); });
        noParam("toggle_god_mode", []() { return GameInterface::ToggleGodMode(); });
        registry["toggle_collision"] = [](const std::string& id, const json& params) {
            std::string refId = params.value("refId", "");
            return GameThread(id, [refId]() { return GameInterface::ToggleCollision(refId); });
        };
        noParam("get_weather", []() { return GameInterface::GetWeather(); });
        noParam("list_weathers", []() { return GameInterface::ListWeathers(); });
        noParam("get_cell_info", []() { return GameInterface::GetCellInfo(); });
        noParam("get_game_time", []() { return GameInterface::GetGameTime(); });
        noParam("get_crosshair_ref", []() { return GameInterface::GetCrosshairRef(); });
        noParam("get_load_order", []() { return GameInterface::GetLoadOrder(); });
        noParam("get_loaded_skse_plugins", []() { return GameInterface::GetLoadedSKSEPlugins(); });
        noParam("discover_all_map_markers", []() { return GameInterface::DiscoverAllMapMarkers(); });
        registry["get_factions"] = [](const std::string& id, const json& params) {
            std::string refId = params.value("refId", "");
            return GameThread(id, [refId]() { return GameInterface::GetFactions(refId); });
        };
        registry["get_player_factions"] = registry["get_factions"];  // backward compat alias
        noParam("get_bounties", []() { return GameInterface::GetBounties(); });
        noParam("get_magic_resistances", []() { return GameInterface::GetMagicResistances(); });
        noParam("get_disease_status", []() { return GameInterface::GetDiseaseStatus(); });
        noParam("get_powers", []() { return GameInterface::GetPowers(); });
        noParam("get_followers", []() { return GameInterface::GetFollowers(); });
        noParam("toggle_immortal_mode", []() { return GameInterface::ToggleImmortalMode(); });
        noParam("get_combat_state", []() { return GameInterface::GetCombatState(); });
        noParam("get_actor_limits", []() { return GameInterface::GetActorLimits(); });
        noParam("get_stuck_anim_states", []() { return GameInterface::GetStuckAnimStates(); });
        noParam("get_menu_state", []() { return GameInterface::GetMenuState(); });
        // expansion #8: close a menu the bug catcher opened. Allow-listed: only the two menus the
        // tour opens itself, never a message box, the console or a loading screen.
        registry["close_menu"] = [](const std::string& id, const json& params) {
            const std::string menu = params.value("menu", "");
            if (menu != "BarterMenu" && menu != "Crafting Menu")
                return MakeResponse(id, false, {}, "close_menu only closes BarterMenu or Crafting Menu").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [menu]() -> json {
                auto* ui = RE::UI::GetSingleton();
                const bool wasOpen = ui && ui->IsMenuOpen(menu);
                if (wasOpen)
                    if (auto* q = RE::UIMessageQueue::GetSingleton()) q->AddMessage(menu, RE::UI_MESSAGE_TYPE::kHide, nullptr);
                return {{"menu", menu}, {"wasOpen", wasOpen}, {"hideQueued", wasOpen}};
            });
        };

        // ---- groups 2-5, from SkyLink upstream v1.7.0 Protocol.cpp (MIT, jarvann/SkryimMCM) ----
        noParam("get_message_box", []() { return UIManager::GetMessageBox(); });
        registry["answer_message_box"] = [](const std::string& id, const json& params) {
            std::string box = params.value("boxId", std::string());
            int button = params.value("button", -1);
            if (box.empty()) return MakeResponse(id, false, {}, "Missing 'boxId' parameter (read the box first)").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [box, button]() { return UIManager::AnswerMessageBox(box, button); });
        };
        noParam("get_session_state", []() { return UtilityManager::GetSessionState(); });
        registry["quit_game"] = [](const std::string& id, const json& params) {
            if (params.value("confirm", std::string()) != "quit") {
                return MakeResponse(id, false, {}, "quit_game needs confirm: \"quit\"").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            }
            return GameThread(id, []() { return UtilityManager::QuitGame(); });
        };
        // {"items": ["0001397E", {"formId": "...", "hand": "left"}], "refId": "", "unequip": false}
        registry["equip_items"] = [](const std::string& id, const json& params) {
            json items = params.value("items", json::array());
            std::string refId = params.value("refId", std::string());
            bool unequip = params.value("unequip", false);
            return GameThread(id, [items, refId, unequip]() { return InventoryManager::EquipItems(items, refId, unequip); });
        };
        // Proves the game-thread fault guard (lane A) by faulting on purpose inside a guarded task. The fault is in our own
        // code with no engine lock or object held, so after it is caught the game is unaffected.
        registry["crash_test"] = [](const std::string& id, const json& params) {
            if (params.value("confirm", std::string()) != "crash-test") {
                return MakeResponse(id, false, {}, "crash_test needs confirm: \"crash-test\"").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            }
            const auto mode = params.value("mode", std::string("null_read"));
            if (mode != "null_read" && mode != "divide_by_zero") {
                return MakeResponse(id, false, {}, "mode must be null_read or divide_by_zero").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            }
            const auto faultsBefore = TaskQueue::FaultCount();
            json out = {{"mode", mode}, {"faultsCaughtBefore", faultsBefore}};
            try {
                auto r = TaskQueue::RunOnGameThread([mode]() -> json {
                    if (mode == "divide_by_zero") {
                        volatile int zero = 0;
                        volatile int value = 1 / zero;
                        return {{"value", static_cast<int>(value)}};
                    }
                    volatile int* nowhere = nullptr;
                    volatile int value = *nowhere;
                    return {{"value", static_cast<int>(value)}};
                });
                out["caught"] = false;
                out["result"] = "No fault was raised (unexpected): " + r.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            } catch (const std::exception& e) {
                out["caught"] = TaskQueue::FaultCount() > faultsBefore;
                out["guardMessage"] = e.what();
            }
            out["faultsCaughtNow"] = TaskQueue::FaultCount();
            return MakeResponse(id, true, out).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };
        // (upstream LoadingScreenSafety): during a loading screen the game thread is busy, so the
        // full check would time out; answer from the menu flag on the pipe thread instead.
        registry["get_game_safety"] = [](const std::string& id, const json&) -> std::string {
            if (EventSystem::LoadingScreenActive()) {
                return MakeResponse(id, true, {{"safe", false}, {"isLoading", true},
                    {"warning", "Game is loading - commands will crash"},
                    {"note", "Answered on the pipe thread: the game thread is busy with the loading screen, so the "
                             "other checks are skipped. Call again once loading has finished."}}).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            }
            return GameThread(id, []() { return GameInterface::GetGameSafety(); });
        };

        // (upstream FEAT-150 / FEAT-280): Papyrus VM diagnostics and the runaway stopper
        registry["get_script_stats"] = [](const std::string& id, const json& params) {
            int top = params.value("top", 15);
            return GameThread(id, [top]() { return ScriptStats::GetScriptStats(top); });
        };
        registry["find_stack_objects"] = [](const std::string& id, const json& params) {
            std::string entry = params.value("entry", "");
            int limit = params.value("limit", 100);
            return GameThread(id, [entry, limit]() { return ScriptStats::FindStackObjects(entry, limit); });
        };
        registry["unregister_updates"] = [](const std::string& id, const json& params) {
            std::vector<std::uint64_t> handles;
            for (const auto& h : params.value("handles", json::array())) {
                try { handles.push_back(std::stoull(h.get<std::string>(), nullptr, 16)); } catch (...) {}
            }
            bool gameTime = params.value("gameTime", false);
            return GameThread(id, [handles, gameTime]() { return ScriptStats::UnregisterUpdates(handles, gameTime); });
        };
        // Pipe thread: it only records handles and starts the pruning thread (upstream ran it in its host DLL)
        registry["block_updates"] = [](const std::string& id, const json& params) {
            return MakeResponse(id, true, ScriptStats::BlockUpdates(params)).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };
        noParam("load_most_recent_save", []() { return GameInterface::LoadMostRecentSave(); });

        // Papyrus Bridge — these run on pipe thread (no game thread needed for catalog)
        registry["get_papyrus_catalog"] = [](const std::string& id, const json&) {
            // Catalog scan is file I/O, safe on any thread
            auto result = GameInterface::GetPapyrusCatalog();
            if (result.contains("error"))
                return MakeResponse(id, false, {}, result["error"].get<std::string>()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return MakeResponse(id, true, result).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };
        registry["scan_papyrus_sources"] = [](const std::string& id, const json&) {
            auto result = GameInterface::ScanPapyrusSources();
            if (result.contains("error"))
                return MakeResponse(id, false, {}, result["error"].get<std::string>()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return MakeResponse(id, true, result).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };
        // get_script_functions is registered below with other formIdParam entries
        registry["call_papyrus_function"] = [](const std::string& id, const json& params) {
            std::string className = params.value("className", "");
            std::string functionName = params.value("functionName", "");
            auto args = params.value("args", json::array());
            if (className.empty() || functionName.empty())
                return MakeResponse(id, false, {}, "Missing className or functionName").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            // DO NOT use GameThread — DispatchStaticCall queues onto the VM which
            // executes on the game thread. If we block the game thread waiting for
            // the result, we deadlock. Call directly from the pipe thread instead.
            auto result = GameInterface::CallPapyrusFunction(className, functionName, args);
            if (result.contains("error"))
                return MakeResponse(id, false, {}, result["error"].get<std::string>()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return MakeResponse(id, true, result).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };
        noParam("get_damage_stats", []() { return GameInterface::GetDamageStats(); });

        registry["set_level"] = [](const std::string& id, const json& params) {
            int level = params.value("level", 1);
            return GameThread(id, [level]() { return GameInterface::SetLevel(level); });
        };

        registry["get_threats"] = [](const std::string& id, const json& params) {
            float radius = params.value("radius", 4096.0f);
            return GameThread(id, [radius]() { return GameInterface::GetThreats(radius); });
        };

        registry["get_nearby_merchants"] = [](const std::string& id, const json& params) {
            float radius = params.value("radius", 4096.0f);
            return GameThread(id, [radius]() { return GameInterface::GetNearbyMerchants(radius); });
        };

        // === Single formId/refId param handlers ===

        auto formIdParam = [&](const char* name, const char* paramName, std::function<json(const std::string&)> fn) {
            registry[name] = [paramName, fn](const std::string& id, const json& params) {
                return RequireStr(id, params, paramName, fn);
            };
        };

        formIdParam("get_quest_stage", "formId", [](const std::string& f) { return GameInterface::GetQuestStage(f); });
        formIdParam("get_quest_stages", "formId", [](const std::string& f) { return GameInterface::GetQuestStages(f); });
        formIdParam("get_quest_aliases", "formId", [](const std::string& f) { return GameInterface::GetQuestAliases(f); });
        formIdParam("complete_quest", "formId", [](const std::string& f) { return GameInterface::CompleteQuest(f); });
        formIdParam("start_quest", "formId", [](const std::string& f) { return GameInterface::StartQuest(f); });
        formIdParam("stop_quest", "formId", [](const std::string& f) { return GameInterface::StopQuest(f); });
        formIdParam("add_spell", "formId", [](const std::string& f) { return GameInterface::AddSpell(f); });
        formIdParam("remove_spell", "formId", [](const std::string& f) { return GameInterface::RemoveSpell(f); });
        formIdParam("add_perk", "formId", [](const std::string& f) { return GameInterface::AddPerk(f); });
        formIdParam("remove_perk", "formId", [](const std::string& f) { return GameInterface::RemovePerk(f); });
        formIdParam("get_actor_info", "formId", [](const std::string& f) { return GameInterface::GetActorInfo(f); });
        formIdParam("equip_item", "formId", [](const std::string& f) { return GameInterface::EquipItem(f); });
        formIdParam("unequip_item", "formId", [](const std::string& f) { return GameInterface::UnequipItem(f); });
        formIdParam("unlock_shout", "formId", [](const std::string& f) { return GameInterface::UnlockShout(f); });
        formIdParam("unlock_door", "refId", [](const std::string& r) { return GameInterface::UnlockDoor(r); });
        formIdParam("kill_actor", "refId", [](const std::string& r) { return GameInterface::KillActor(r); });
        registry["play_idle"] = [](const std::string& id, const json& params) {
            std::string idleFormId = params.value("idleFormId", "");
            std::string refId = params.value("refId", "");
            if (idleFormId.empty())
                return MakeResponse(id, false, {}, "Missing idleFormId").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [idleFormId, refId]() { return GameInterface::PlayIdle(idleFormId, refId); });
        };
        registry["get_current_idle"] = [](const std::string& id, const json& params) {
            std::string refId = params.value("refId", "");
            return GameThread(id, [refId]() { return GameInterface::GetCurrentIdle(refId); });
        };
        registry["stop_idle"] = [](const std::string& id, const json& params) {
            std::string refId = params.value("refId", "");
            return GameThread(id, [refId]() { return GameInterface::StopIdle(refId); });
        };

        formIdParam("get_npc_detailed_info", "refId", [](const std::string& r) { return GameInterface::GetNPCDetailedInfo(r); });
        formIdParam("get_npc_inventory", "refId", [](const std::string& r) { return GameInterface::GetInventory(r); });
        formIdParam("get_container_inventory", "refId", [](const std::string& r) { return GameInterface::GetContainerInventory(r); });
        formIdParam("get_detection_level", "refId", [](const std::string& r) { return GameInterface::GetDetectionLevel(r); });
        formIdParam("get_mod_formid_prefix", "modName", [](const std::string& m) { return GameInterface::GetModFormIdPrefix(m); });
        formIdParam("set_weather", "weather", [](const std::string& w) { return GameInterface::SetWeather(w); });
        formIdParam("load_save", "saveName", [](const std::string& s) { return GameInterface::LoadSave(s); });
        formIdParam("get_merchant_inventory", "refId", [](const std::string& r) { return GameInterface::GetMerchantInventory(r); });
        formIdParam("clear_bounty", "factionFormId", [](const std::string& f) { return GameInterface::ClearBounty(f); });
        formIdParam("play_music", "formId", [](const std::string& f) { return GameInterface::PlayMusic(f); });
        noParam("stop_music", []() { return GameInterface::StopMusic(); });
        formIdParam("get_spell_details", "formId", [](const std::string& f) { return GameInterface::GetSpellDetails(f); });
        formIdParam("get_enchantment_info", "formId", [](const std::string& f) { return GameInterface::GetEnchantmentInfo(f); });
        formIdParam("get_script_functions", "className", [](const std::string& c) { return GameInterface::GetScriptFunctions(c); });
        formIdParam("get_scripts_on_ref", "refId", [](const std::string& r) { return GameInterface::GetScriptsOnRef(r); });
        // Optional refId -> player, matching the C++ function and the MCP tool.
        registry["get_script_timers"] = [](const std::string& id, const json& params) {
            std::string r = params.value("refId", std::string("player"));
            return GameThread(id, [r]() { return GameInterface::GetScriptTimers(r); });
        };

        // === Multi-param handlers ===

        registry["execute_command"] = [](const std::string& id, const json& params) {
            std::string command = params.value("command", "");
            if (command.empty()) return MakeResponse(id, false, {}, "Missing 'command' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            if (TestScene::MovesByLoading(command)) {   // the loading screen runs inside the command: it timed out although it worked
                json r = TestScene::RunMove(command);
                if (r.contains("error")) return MakeResponse(id, false, {}, r["error"].get<std::string>()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
                return MakeResponse(id, true, r).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            }
            return GameThread(id, [command]() {
                json r = GameInterface::ExecuteConsoleCommand(command);
                std::string low = command;
                std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (TestScene::IsCalm() && low.find("startcombat") != std::string::npos)
                    r["note"] = "Calm is on (setup_test or set_scene switched combat AI and detection off): nobody will fight until set_scene calm=off";
                return r;
            });
        };

        registry["add_item"] = [](const std::string& id, const json& params) {
            std::string formId = params.value("formId", "");
            int count = params.value("count", 1);
            if (formId.empty()) return MakeResponse(id, false, {}, "Missing 'formId' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [formId, count]() { return GameInterface::AddItem(formId, count); });
        };

        registry["remove_item"] = [](const std::string& id, const json& params) {
            std::string formId = params.value("formId", "");
            int count = params.value("count", 1);
            if (formId.empty()) return MakeResponse(id, false, {}, "Missing 'formId' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [formId, count]() { return GameInterface::RemoveItem(formId, count); });
        };

        registry["set_actor_value"] = [](const std::string& id, const json& params) {
            std::string attribute = params.value("attribute", "");
            float value = params.value("value", 0.0f);
            std::string refId = params.value("refId", "");
            if (attribute.empty()) return MakeResponse(id, false, {}, "Missing 'attribute' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [attribute, value, refId]() { return GameInterface::SetActorValue(attribute, value, refId); });
        };

        registry["teleport"] = [](const std::string& id, const json& params) {
            std::string cellId = params.value("cellId", "");
            if (cellId.empty()) return MakeResponse(id, false, {}, "Missing 'cellId' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [cellId]() { return GameInterface::Teleport(cellId); });
        };

        registry["place_at_player"] = [](const std::string& id, const json& params) {
            std::string baseId = params.value("baseId", "");
            int count = params.value("count", 1);
            int level = params.value("level", 0);   // leveled lists only; 0 = the player's level
            if (baseId.empty()) return MakeResponse(id, false, {}, "Missing 'baseId' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [baseId, count, level]() { return GameInterface::PlaceAtPlayer(baseId, count, level); });
        };

        registry["reload_texture"] = [](const std::string& id, const json& params) {
            if (params.value("revert", false)) {
                std::vector<std::string> keys;
                for (const auto& p : params.value("paths", json::array())) if (p.is_string()) keys.push_back(p.get<std::string>());
                return GameThread(id, [keys]() { return TextureReload::Revert(keys); });
            }
            // "paths": plain strings, or {"path", "from"} pairs
            std::vector<std::pair<std::string, std::string>> paths;
            if (params.contains("paths") && params["paths"].is_array())
                for (const auto& p : params["paths"]) {
                    if (p.is_string()) paths.emplace_back(p.get<std::string>(), "");
                    else if (p.is_object()) paths.emplace_back(p.value("path", std::string{}), p.value("from", std::string{}));
                }
            if (auto one = params.value("path", std::string{}); !one.empty()) paths.emplace_back(one, params.value("from", std::string{}));
            if (paths.empty()) return MakeResponse(id, false, {}, "Missing 'path' or 'paths'").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [paths]() { return TextureReload::Reload(paths); });
        };


        // {"script": "MyScript", "checkOnly": false}
        registry["reload_script"] = [](const std::string& id, const json& params) {
            const auto script = params.value("script", std::string());
            const bool check = params.value("checkOnly", false);
            const auto from = params.value("from", std::string());
            return GameThread(id, [script, from, check]() { return ScriptReload::Reload(script, from, check); });
        };
        registry["probe_script"] = [](const std::string& id, const json& params) {
            return GameThread(id, [params]() { return ScriptReload::Probe(params); });
        };

        registry["teleport_back"] = [](const std::string& id, const json& params) {
            // no marker id is taken from the caller; the plugin uses the one it placed this game
            bool move = params.value("move", true);
            return GameThread(id, [move]() { return GameInterface::TeleportBack(move); });
        };

        registry["set_quest_stage"] = [](const std::string& id, const json& params) {
            std::string formId = params.value("formId", "");
            int stage = params.value("stage", 0);
            if (formId.empty()) return MakeResponse(id, false, {}, "Missing 'formId' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [formId, stage]() { return GameInterface::SetQuestStage(formId, stage); });
        };

        registry["set_actor_value_on"] = [](const std::string& id, const json& params) {
            std::string actorId = params.value("actorFormId", "");
            std::string attribute = params.value("attribute", "");
            float value = params.value("value", 0.0f);
            if (actorId.empty() || attribute.empty()) return MakeResponse(id, false, {}, "Missing parameters").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [actorId, attribute, value]() { return GameInterface::SetActorValue(attribute, value, actorId); });
        };

        registry["move_actor_to"] = [](const std::string& id, const json& params) {
            std::string actorId = params.value("actorFormId", "");
            std::string target = params.value("target", "");
            if (actorId.empty()) return MakeResponse(id, false, {}, "Missing 'actorFormId' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [actorId, target]() { return GameInterface::MoveActorTo(actorId, target); });
        };

        registry["set_relationship_rank"] = [](const std::string& id, const json& params) {
            std::string actorId = params.value("actorFormId", "");
            int rank = params.value("rank", 0);
            if (actorId.empty()) return MakeResponse(id, false, {}, "Missing 'actorFormId' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [actorId, rank]() { return GameInterface::SetRelationshipRank(actorId, rank); });
        };

        registry["lock_door"] = [](const std::string& id, const json& params) {
            std::string refId = params.value("refId", "");
            int lockLevel = params.value("lockLevel", 1);
            if (refId.empty()) return MakeResponse(id, false, {}, "Missing 'refId' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [refId, lockLevel]() { return GameInterface::LockDoor(refId, lockLevel); });
        };

        // ---- reference control, finders, VFS configs, state getters ----
        formIdParam("get_ref_state", "refId", [](const std::string& r) { return WorldManager::GetRefState(r); });
        for (const bool enable : { false, true }) {
            registry[enable ? "enable_ref" : "disable_ref"] = [enable](const std::string& id, const json& params) {
                std::string refId = params.value("refId", "");
                const bool force = params.value("force", false);
                if (refId.empty()) return MakeResponse(id, false, {}, "Missing 'refId' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
                return GameThread(id, [refId, enable, force]() { return WorldManager::SetRefEnabled(refId, enable, force); });
            };
        }
        formIdParam("delete_ref", "refId", [](const std::string& r) { return WorldManager::DeleteRef(r); });
        registry["find_cell"] = [](const std::string& id, const json& params) {
            std::string query = params.value("query", "");
            int limit = params.value("limit", 25);
            if (query.empty()) return MakeResponse(id, false, {}, "Missing 'query' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [query, limit]() { return WorldManager::FindCell(query, limit); });
        };
        registry["move_to_npc"] = [](const std::string& id, const json& params) {
            std::string query = params.value("query", "");
            if (query.empty()) return MakeResponse(id, false, {}, "Missing 'query' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [query]() { return WorldManager::MoveToNpc(query); });
        };
        registry["read_plugin_config"] = [](const std::string& id, const json& params) {
            std::string filename = params.value("filename", "");
            return GameThread(id, [filename]() { return UtilityManager::ReadPluginConfig(filename); });
        };
        registry["list_plugin_configs"] = [](const std::string& id, const json& params) {
            std::string pattern = params.value("pattern", "*");
            return GameThread(id, [pattern]() { return UtilityManager::ListPluginConfigs(pattern); });
        };
        registry["get_toggle_state"] = [](const std::string& id, const json&) {
            return GameThread(id, []() { return UtilityManager::GetToggleState(); });
        };
        registry["set_master_volume"] = [](const std::string& id, const json& params) {
            const float volume = params.value("volume", -1.0f);
            return GameThread(id, [volume]() { return UtilityManager::SetMasterVolume(volume); });
        };
        registry["asset_exists"] = [](const std::string& id, const json& params) {
            json paths = params.value("paths", json::array());
            return GameThread(id, [paths]() { return UtilityManager::AssetExists(paths); });
        };
        registry["get_loaded_models"] = [](const std::string& id, const json& params) {
            std::string filter = params.value("filter", "");
            int limit = params.value("limit", 200);
            return GameThread(id, [filter, limit]() { return UtilityManager::GetLoadedModels(filter, limit); });
        };
        registry["get_loaded_model_forms"] = [](const std::string& id, const json& params) {
            std::string path = params.value("path", "");
            int limit = params.value("limit", 50);
            if (path.empty()) return MakeResponse(id, false, {}, "Missing 'path' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [path, limit]() { return UtilityManager::GetLoadedModelForms(path, limit); });
        };
        registry["find_forms"] = [](const std::string& id, const json& params) {
            std::string query = params.value("query", "");
            std::string type = params.value("type", "");
            int limit = params.value("limit", 25);
            if (query.empty()) return MakeResponse(id, false, {}, "Missing 'query' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [query, type, limit]() { return WorldManager::FindForms(query, type, limit); });
        };
        // C: Where Is It index (every source of an item / what an NPC gives), whole load order
        registry["look_at"] = [](const std::string& id, const json& params) {
            int limit = params.value("limit", 5);
            float range = params.value("range", 6000.0f);
            bool debug = params.value("debug", false);
            return GameThread(id, [limit, range, debug]() { return GameInterface::LookAt(limit, range, debug); });
        };
        // keys, menus and dialogue. They wait for the game between steps, so they run on this pipe thread.
        const auto stepped = [](const char* name, json (*fn)(const json&)) {
            registry[name] = [fn](const std::string& id, const json& params) {
                json r = fn(params);
                if (r.contains("error")) return MakeResponse(id, false, {}, r["error"].get<std::string>()).dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
                return MakeResponse(id, true, r).dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
            };
        };
        stepped("press_key", MenuControl::PressKey);
        stepped("read_menu", MenuControl::ReadMenu);
        stepped("select_menu_item", MenuControl::SelectItem);
        stepped("dialogue", MenuControl::Dialogue);
        stepped("watch_action", Watch::Run);
        stepped("set_scene", TestScene::Set);
        stepped("measure_performance", Performance::Measure);
        stepped("mcm_settings", [](const json& p) { return McmBackup::Run(p.value("action", std::string("status")), p.value("older", false)); });
        // to #9
        const auto onGameThread = [](const char* name, json (*fn)(const json&)) {
            registry[name] = [fn](const std::string& id, const json& params) { return GameThread(id, [fn, params]() { return fn(params); }); };
        };
        onGameThread("inspect_mesh", MeshInspect::Inspect);
        onGameThread("check_path", PathCheck::Check);
        onGameThread("edit_navmesh_link", PathCheck::EditLink);
        stepped("change_actor", ActorEdit::ChangeAndCheck);
        onGameThread("control_quest", ActorEdit::ControlQuest);
        stepped("start_story_quest", StoryEvent::Start);
        // each condition of a record with its live value
        registry["explain_conditions"] = [](const std::string& id, const json& params) {
            if (params.value("formId", std::string()).empty()) return MakeResponse(id, false, {}, "Missing 'formId' parameter").dump() + "\n";
            return GameThread(id, [params]() { return ConditionCheck::Check(params); });
        };
        // aim the free camera. The report runs a few frames later, so it says where the camera really went.
        registry["aim_camera"] = [](const std::string& id, const json& params) {
            const std::string action = params.value("action", std::string("aim"));
            if (action != "aim" && action != "read" && action != "release")
                return MakeResponse(id, false, {}, "action must be aim, read or release").dump() + "\n";
            if (action == "read") return GameThread(id, []() { return CameraAim::Report(); });
            if (action == "release") return GameThread(id, []() { return CameraAim::Release(); });
            json r = TaskQueue::RunOnGameThread([params]() { return CameraAim::Aim(params); });
            if (r.contains("again")) {   // the player's own body, coming out of first person
                std::this_thread::sleep_for(std::chrono::milliseconds(600));
                r = TaskQueue::RunOnGameThread([params]() { return CameraAim::Aim(params); });
                if (r.contains("again")) {   // a load in between: that game's view is not ours to change
                    TaskQueue::RunOnGameThread([]() { return CameraAim::Release(); });
                    r = {{"error", "The view changed while the camera was being placed: aim again"}};
                }
            }
            if (r.contains("error")) return MakeResponse(id, false, {}, r["error"].get<std::string>()).dump() + "\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            return GameThread(id, [r]() { json now = CameraAim::Report(); now.update(r); return now; });
        };
        registry["where_is_item"] = [](const std::string& id, const json& params) {
            std::string item = params.value("item", "");
            int places = params.value("places", 10);
            int timeout = params.value("timeout_ms", 90000);
            int limit = params.value("limit", 25);
            if (item.empty()) return MakeResponse(id, false, {}, "Missing 'item' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            json r = WhereIsIt::Item(item, places, timeout, limit);
            if (r.contains("error")) return MakeResponse(id, false, {}, r["error"].get<std::string>()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return MakeResponse(id, true, r).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        };
        registry["where_is_npc"] = [](const std::string& id, const json& params) {
            std::string npc = params.value("npc", "");
            int places = params.value("places", 10);
            int limit = params.value("limit", 25);
            if (npc.empty()) return MakeResponse(id, false, {}, "Missing 'npc' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [npc, places, limit]() { return WhereIsIt::Npc(npc, places, limit); });
        };
        registry["find_item_in_containers"] = [](const std::string& id, const json& params) {
            std::string item = params.value("item", "");
            float radius = params.value("radius", 4096.0f);
            int limit = params.value("limit", 25);
            if (item.empty()) return MakeResponse(id, false, {}, "Missing 'item' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [item, radius, limit]() { return WorldManager::FindItemInContainers(item, radius, limit); });
        };
        registry["get_npc_ai_state"] = [](const std::string& id, const json& params) {
            std::string refId = params.value("refId", "");
            json vars = params.value("graphVariables", json::array());
            if (refId.empty()) return MakeResponse(id, false, {}, "Missing 'refId' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [refId, vars]() { return WorldManager::GetNpcAiState(refId, vars); });
        };
        registry["get_actor_effects"] = [](const std::string& id, const json& params) {
            std::string refId = params.value("refId", "");
            std::string filter = params.value("filter", "");
            return GameThread(id, [refId, filter]() { return PlayerQueries::GetActiveEffectsFor(refId, filter); });
        };

        registry["get_nearby_npcs"] = [](const std::string& id, const json& params) {
            float radius = params.value("radius", 4096.0f);
            return GameThread(id, [radius]() { return GameInterface::GetNearbyNPCs(radius); });
        };

        registry["get_nearby_objects"] = [](const std::string& id, const json& params) {
            WorldManager::NearbyQuery q;
            q.radius = params.value("radius", q.radius);
            q.type = params.value("type", q.type);
            q.match = params.value("match", q.match);
            q.around = params.value("around", q.around);
            q.unblocked = params.value("unblocked", false);
            q.group = params.value("group", false);
            q.onScreen = params.value("onScreen", false) || (q.unblocked && !q.group);   // grouping ignores unblocked
            q.includeDisabled = params.value("includeDisabled", false);
            q.detail = params.value("detail", false);
            return GameThread(id, [q]() { return GameInterface::GetNearbyObjects(q); });
        };

        registry["set_game_time"] = [](const std::string& id, const json& params) {
            float hours = params.value("hours", 12.0f);
            return GameThread(id, [hours]() { return GameInterface::SetGameTime(hours); });
        };

        registry["show_notification"] = [](const std::string& id, const json& params) {
            std::string message = params.value("message", "");
            if (message.empty()) return MakeResponse(id, false, {}, "Missing 'message' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [message]() { return GameInterface::ShowNotification(message); });
        };

        registry["search_forms"] = [](const std::string& id, const json& params) {
            std::string query = params.value("query", "");
            std::string typeFilter = params.value("type", "all");
            int maxResults = params.value("maxResults", 25);
            if (query.empty()) return MakeResponse(id, false, {}, "Missing 'query' parameter").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [query, typeFilter, maxResults]() { return GameInterface::SearchForms(query, typeFilter, maxResults); });
        };

        // Raw lookup (no MergeMap translation): editorId, runtime formId, or plugin + localId.
        registry["lookup_form"] = [](const std::string& id, const json& params) {
            std::string e = params.value("editorId", "");
            std::string f = params.value("formId", "");
            std::string p = params.value("plugin", "");
            std::string l = params.value("localId", "");
            if (e.empty() && f.empty() && (p.empty() || l.empty()))
                return MakeResponse(id, false, {}, "Give editorId, formId, or plugin + localId").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            return GameThread(id, [e, f, p, l]() { return GameInterface::LookupForm(e, f, p, l); });
        };

        return registry;
    }

    // add {"clock": {recvTick, doneTick, wall, seq, gameStart?, gameDone?}} to a serialized response object.
    // Every response is a MakeResponse object dumped as one line ending in "}\n", so the block is spliced before the
    // last brace; anything else is returned untouched.
    // seqStart = the newest event seq when the request ARRIVED: pass it as wait_for's sinceSeq to catch an event the
    // command itself caused (`seq`, sampled after the handler, already includes that event).
    static std::string WithClock(std::string a_resp, std::uint64_t a_recvTick, std::uint64_t a_seqStart) {
        if (a_resp.size() < 3 || a_resp.compare(a_resp.size() - 2, 2, "}\n") != 0) {
            return a_resp;
        }
        json c = {{"recvTick", a_recvTick}, {"doneTick", Clock::TickMs()}, {"wall", Clock::WallMs()},
                  {"seqStart", a_seqStart}, {"seq", EventSystem::GetSingleton().CurrentSeq()}};
        const auto& span = TaskQueue::LastSpan();
        if (span.start) {
            c["gameStart"] = span.start;   // the work's own start/done on the game thread
            c["gameDone"] = span.done;
        }
        const bool empty = a_resp.size() >= 3 && a_resp[a_resp.size() - 3] == '{';
        a_resp.insert(a_resp.size() - 2, std::string(empty ? "" : ",") + "\"clock\":" + c.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        return a_resp;
    }

    static std::string HandleRequestInner(const std::string& requestLine);

    std::string HandleRequest(const std::string& requestLine) {
        const std::uint64_t recv = Clock::TickMs();
        const std::uint64_t seqStart = EventSystem::GetSingleton().CurrentSeq();
        TaskQueue::LastSpan() = {};
        std::string r;
        try {   // nothing may escape onto the pipe thread (an uncaught throw there ends the game)
            r = HandleRequestInner(requestLine);
        } catch (const std::exception& e) {
            r = MakeResponse("", false, {}, std::string("internal error: ") + e.what()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        } catch (...) {
            r = MakeResponse("", false, {}, "internal error").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        }
        return WithClock(std::move(r), recv, seqStart);
    }

    static std::string HandleRequestInner(const std::string& requestLine) {
        json request;
        try {
            request = json::parse(requestLine);
        } catch (const json::parse_error& e) {
            return MakeResponse("", false, {}, std::string("JSON parse error: ") + e.what()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        }
        if (!request.is_object()) {   // `[]` or `7` used to throw from request.value
            return MakeResponse("", false, {}, "Request must be a JSON object").dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        }

        std::string id = request.value("id", "");
        std::string action = request.value("action", "");
        json params = request.value("params", json::object());

        // Safety gate — refuse state-changing actions in unsafe states before dispatch.
        if (auto blocked = CheckSafetyGate(id, action, params)) {
            return *blocked;
        }
        TaskQueue::LastSpan() = {};   // the gate's own game-thread check must not be reported as the work's span

        try {
            auto& registry = GetRegistry();
            auto it = registry.find(action);
            if (it == registry.end()) {
                return MakeResponse(id, false, {}, "Unknown action: " + action).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            }
            return it->second(id, params);
        } catch (const std::exception& e) {
            SKSE::log::error("Error handling action '{}': {}", action, e.what());
            return MakeResponse(id, false, {}, e.what()).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        }
    }

}
