#include "EventSystem.h"
#include "HostApi.h"
namespace Conduit::HostLogic { void GameEvent(int kind); }   // HostSide.cpp
#include "Clock.h"
#include "Helpers.h"
#include "Recorder.h"
#include "ScriptStats.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <unordered_set>

namespace Conduit {

    EventSystem& EventSystem::GetSingleton() {
        static EventSystem instance;
        return instance;
    }

    void EventSystem::Register() {
        auto* holder = RE::ScriptEventSourceHolder::GetSingleton();
        if (!holder) {
            SKSE::log::error("Failed to get ScriptEventSourceHolder");
            return;
        }

        holder->AddEventSink<RE::TESCombatEvent>(this);
        holder->AddEventSink<RE::TESDeathEvent>(this);
        holder->AddEventSink<RE::TESQuestStageEvent>(this);
        holder->AddEventSink<RE::TESQuestStartStopEvent>(this);
        holder->AddEventSink<RE::TESActorLocationChangeEvent>(this);
        holder->AddEventSink<RE::TESCellFullyLoadedEvent>(this);
        holder->AddEventSink<RE::TESContainerChangedEvent>(this);
        holder->AddEventSink<RE::TESEquipEvent>(this);
        holder->AddEventSink<RE::TESHitEvent>(this);
        holder->AddEventSink<RE::TESSpellCastEvent>(this);
        holder->AddEventSink<RE::TESActivateEvent>(this);
        holder->AddEventSink<RE::TESOpenCloseEvent>(this);
        holder->AddEventSink<RE::TESSleepStopEvent>(this);
        holder->AddEventSink<RE::TESWaitStopEvent>(this);
        holder->AddEventSink<RE::TESLockChangedEvent>(this);
        holder->AddEventSink<RE::TESTrackedStatsEvent>(this);

        try { holder->AddEventSink<RE::TESFastTravelEndEvent>(this); } catch (...) {}

        holder->AddEventSink<RE::TESLoadGameEvent>(this);
        holder->AddEventSink<RE::TESObjectLoadedEvent>(this);
        holder->AddEventSink<RE::TESCellAttachDetachEvent>(this);
        holder->AddEventSink<RE::TESMagicEffectApplyEvent>(this);
        holder->AddEventSink<RE::TESFormDeleteEvent>(this);
        holder->AddEventSink<RE::TESResetEvent>(this);
        holder->AddEventSink<RE::TESSwitchRaceCompleteEvent>(this);
        if (auto* steps = RE::BGSFootstepManager::GetSingleton()) {
            steps->AddEventSink(static_cast<RE::BSTEventSink<RE::BGSFootstepEvent>*>(this));   // muted
        }
        if (auto* ui = RE::UI::GetSingleton()) {
            ui->AddEventSink<RE::MenuOpenCloseEvent>(this);
        }

        SKSE::log::info("Event system registered for 25 event types");
    }

    void EventSystem::Unregister() {
        auto* holder = RE::ScriptEventSourceHolder::GetSingleton();
        if (!holder) return;

        holder->RemoveEventSink<RE::TESCombatEvent>(this);
        holder->RemoveEventSink<RE::TESDeathEvent>(this);
        holder->RemoveEventSink<RE::TESQuestStageEvent>(this);
        holder->RemoveEventSink<RE::TESQuestStartStopEvent>(this);
        holder->RemoveEventSink<RE::TESActorLocationChangeEvent>(this);
        holder->RemoveEventSink<RE::TESCellFullyLoadedEvent>(this);
        holder->RemoveEventSink<RE::TESContainerChangedEvent>(this);
        holder->RemoveEventSink<RE::TESEquipEvent>(this);
        holder->RemoveEventSink<RE::TESHitEvent>(this);
        holder->RemoveEventSink<RE::TESSpellCastEvent>(this);
        holder->RemoveEventSink<RE::TESActivateEvent>(this);
        holder->RemoveEventSink<RE::TESOpenCloseEvent>(this);
        holder->RemoveEventSink<RE::TESSleepStopEvent>(this);
        holder->RemoveEventSink<RE::TESWaitStopEvent>(this);
        holder->RemoveEventSink<RE::TESLockChangedEvent>(this);
        holder->RemoveEventSink<RE::TESTrackedStatsEvent>(this);
        try { holder->RemoveEventSink<RE::TESFastTravelEndEvent>(this); } catch (...) {}
        holder->RemoveEventSink<RE::TESLoadGameEvent>(this);
        holder->RemoveEventSink<RE::TESObjectLoadedEvent>(this);
        holder->RemoveEventSink<RE::TESCellAttachDetachEvent>(this);
        holder->RemoveEventSink<RE::TESMagicEffectApplyEvent>(this);
        holder->RemoveEventSink<RE::TESFormDeleteEvent>(this);
        holder->RemoveEventSink<RE::TESResetEvent>(this);
        holder->RemoveEventSink<RE::TESSwitchRaceCompleteEvent>(this);
        if (auto* steps = RE::BGSFootstepManager::GetSingleton()) {
            steps->RemoveEventSink(static_cast<RE::BSTEventSink<RE::BGSFootstepEvent>*>(this));
        }
        if (auto* ui = RE::UI::GetSingleton()) {
            ui->RemoveEventSink<RE::MenuOpenCloseEvent>(this);
        }
    }

    // Known framework quests that fire events constantly
    static const std::unordered_set<std::string> SUPPRESSED_QUEST_FORMIDS = {
        "FEBD3801",  // NFF Quest Alias NPC — cycles start/stop dozens of times
        "000F9075",  // Framework quest — cycles start/stop and stage 0 constantly
        "F30C44FC",  // Follower Object Awareness — cycles start/stop repeatedly
    };

    // Event types that are always muted (too noisy to report individually)
    static const std::unordered_set<std::string> MUTED_EVENT_TYPES = {
        "cell_loaded",  // 50+ events per fast travel as worldspace streams in
        // high-volume engine events, kept out of poll_events but visible to wait_for
        "object_loaded", "cell_attach", "magic_effect_apply", "form_delete", "reset",
        "footstep",     // every actor's every step
    };

    static bool IsMutedEvent(const std::string& eventType, const json& data) {
        if (MUTED_EVENT_TYPES.count(eventType)) return true;
        if (eventType == "quest_start_stop" || eventType == "quest_stage") {
            auto formId = data.value("questFormId", "");
            if (SUPPRESSED_QUEST_FORMIDS.count(formId)) return true;
        }
        return false;
    }

    void EventSystem::PushEvent(const std::string& eventType, json data) {
        bool muted = IsMutedEvent(eventType, data);
        json event;
        event["type"] = "event";
        event["event"] = eventType;
        event["data"] = std::move(data);
        event["tick"] = Clock::TickMs();      // the shared clock, stamped where the event happened
        event["wall"] = Clock::WallMs();
        event["tid"] = Clock::ThreadId();

        bool notify = false;
        // + the recorder's form lookups (one per id-like field) run HERE, before the lock,
        // since they depend only on the data; the append itself stays inside the lock so lines keep seq order.
        const bool recording = Recorder::Get().Active();
        json owners = recording ? Recorder::OwnersFor(event["data"]) : json::object();
        {
            std::lock_guard lock(_mutex);
            const std::uint64_t seq = ++_seq;
            event["seq"] = seq;
            if (muted) {
                event["muted"] = true;
            }
            // the recorder keeps every event (muted ones too). Lock order is always EventSystem ->
            // Recorder; the Recorder never calls back into EventSystem.
            if (recording) {
                Recorder::Get().OnEventWithOwners(event, std::move(owners));
            }
            if (muted) {
                std::string key = event["data"].value("questFormId", eventType);
                _mutedCounts[key]++;
            }
            // every event, muted or not, goes into the wait_for ring -- except footsteps nobody waits for, which
            // would push everything else out of it (2,048 steps evict an awaited event).
            // a muted event is never queued, so the ring takes it by MOVE instead of a deep copy.
            const bool toRing = eventType != "footstep" || _footstepWaiters > 0;
            if (!muted) {
                if (_eventQueue.size() >= MAX_QUEUE_SIZE) {
                    _eventQueue.pop();
                    ++_dropped;        // the cap used to drop silently
                    ++_droppedTotal;
                }
                if (toRing) {
                    _ring.push_back({seq, eventType, event});
                }
                _eventQueue.push(std::move(event));
            } else if (toRing) {
                _ring.push_back({seq, eventType, std::move(event)});
            }
            if (_ring.size() > kRingSize) {
                _ring.pop_front();
            }
            notify = _waiters > 0;
        }
        if (notify) {
            _cv.notify_all();
        }
    }

    std::uint64_t EventSystem::CurrentSeq() const {
        std::lock_guard lock(_mutex);
        return _seq;
    }

    json EventSystem::TakeDropped() {
        std::lock_guard lock(_mutex);
        json out = {{"dropped", _dropped}, {"droppedTotal", _droppedTotal}};
        _dropped = 0;
        return out;
    }

    static bool Matches(const json& a_event, const std::string& a_type, const json& a_match) {
        if (a_event.value("event", "") != a_type) return false;
        if (!a_match.is_object()) return true;
        const auto& data = a_event["data"];
        for (auto& [k, v] : a_match.items()) {
            if (!data.contains(k)) return false;
            const auto& d = data[k];
            // compare as strings so "opening": true and "opening": "true" both work, and form ids compare as text
            const std::string want = v.is_string() ? v.get<std::string>() : v.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            const std::string got = d.is_string() ? d.get<std::string>() : d.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            if (want != got) return false;
        }
        return true;
    }

    json EventSystem::WaitFor(const std::string& a_type, const json& a_match, std::uint64_t a_sinceSeq, int a_timeoutMs) {
        const auto t0 = std::chrono::steady_clock::now();
        const auto deadline = t0 + std::chrono::milliseconds(a_timeoutMs);
        std::unique_lock lock(_mutex);
        ++_waiters;
        const bool footWait = a_type == "footstep";
        if (footWait) ++_footstepWaiters;
        std::uint64_t scanned = a_sinceSeq;
        bool overrun = false;
        json found;
        while (true) {
            // scan only events newer than the last one looked at. ring seqs are consecutive except where a
            // footstep was skipped, so jump straight to the first candidate by index (a lower bound, then step forward)
            // instead of re-reading every entry's seq from its JSON on each wake.
            if (!_ring.empty()) {
                const std::uint64_t oldest = _ring.front().seq;
                if (oldest > scanned + 1) {
                    overrun = true;    // events between scanned and oldest fell out of the ring unseen
                }
                size_t i = scanned >= oldest ? static_cast<size_t>(std::min<std::uint64_t>(scanned - oldest, _ring.size()))
                                             : 0;
                while (i > 0 && _ring[i - 1].seq > scanned) --i;          // skipped footsteps make the guess too far
                for (; i < _ring.size(); ++i) {
                    const auto& e = _ring[i];
                    if (e.seq <= scanned) continue;
                    scanned = e.seq;
                    if (e.type == a_type && Matches(e.ev, a_type, a_match)) {
                        found = e.ev;
                        break;
                    }
                }
            }
            if (!found.is_null()) break;
            if (std::chrono::steady_clock::now() >= deadline) break;   // checked AFTER a scan, so a final scan
            _cv.wait_until(lock, deadline);                            // always follows the last wake
        }
        --_waiters;
        if (footWait) --_footstepWaiters;
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        json out = {{"matched", !found.is_null()}, {"seq", _seq}, {"waitedMs", waited}, {"ringOverrun", overrun}};
        if (!found.is_null()) out["event"] = found;
        return out;
    }

    std::vector<json> EventSystem::DrainEvents() {
        std::lock_guard lock(_mutex);
        std::vector<json> events;
        while (!_eventQueue.empty()) {
            events.push_back(_eventQueue.front());
            _eventQueue.pop();
        }
        return events;
    }

    json EventSystem::GetMutedSummary() {
        std::lock_guard lock(_mutex);
        json summary = json::object();
        int total = 0;
        for (auto& [key, count] : _mutedCounts) {
            summary[key] = count;
            total += count;
        }
        _mutedCounts.clear();
        return {{"muted", summary}, {"mutedTotal", total}};
    }

    bool EventSystem::HasEvents() const {
        std::lock_guard lock(_mutex);
        return !_eventQueue.empty();
    }

    // Use shared helpers from Helpers.h
    using Helpers::GetRefName;
    using Helpers::GetFormName;

    // ==================== Event Handlers ====================

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESCombatEvent* event, RE::BSTEventSource<RE::TESCombatEvent>*) {
        if (!event || !event->actor) return RE::BSEventNotifyControl::kContinue;
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (event->actor.get() != player) return RE::BSEventNotifyControl::kContinue;

        std::string state;
        switch (event->newState.get()) {
            case RE::ACTOR_COMBAT_STATE::kNone: state = "ended"; break;
            case RE::ACTOR_COMBAT_STATE::kCombat: state = "started"; break;
            case RE::ACTOR_COMBAT_STATE::kSearching: state = "searching"; break;
        }
        PushEvent("combat", {{"state", state}, {"target", event->targetActor ? GetRefName(event->targetActor.get()) : "none"}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESDeathEvent* event, RE::BSTEventSource<RE::TESDeathEvent>*) {
        if (!event || !event->actorDying) return RE::BSEventNotifyControl::kContinue;
        PushEvent("death", {
            {"actor", GetRefName(event->actorDying.get())},
            {"actorFormId", std::format("{:08X}", event->actorDying->GetFormID())},
            {"killer", event->actorKiller ? GetRefName(event->actorKiller.get()) : "none"},
            {"dead", event->dead}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    // Every quest stage the game sets, appended to a durable TSV in the SKSE
    // log dir whatever else is running (polling and the Recorder only see what happens while a client listens).
    // The file outlives the session, so a census row that looks unset can be checked against real play: a stage that
    // shows here WAS set, by whatever path (native code, runtime values, console). Columns: wall ms, plugin, local id,
    // runtime FormID, stage, log item index. The plugin + local id identify the quest across load orders.
    // One row per quest-stage event; the event carries the log item index. A row proves the stage was set; an
    // absent row proves nothing.
    static void AppendQuestStageLog(RE::FormID formID, std::uint16_t stage, std::uint8_t item) {
        static std::mutex m;
        static std::ofstream out;
        std::lock_guard lock(m);
        if (!out.is_open()) {
            auto dir = SKSE::log::log_directory();
            if (!dir) return;
            const auto path = *dir / "Vahlok_Conduit_QuestStages.tsv";
            const bool fresh = !std::filesystem::exists(path);
            out.open(path, std::ios::app);
            if (!out.is_open()) return;
            if (fresh) out << "wall_ms\tplugin\tlocal\tformid\tstage\tlog_item\n";
        }
        std::string plugin = "?";
        std::uint32_t local = formID & 0xFFFFFF;
        if (auto* form = RE::TESForm::LookupByID(formID)) {
            if (auto* file = form->GetFile(0)) {
                plugin = std::string(file->GetFilename());
                if (file->IsLight()) local = formID & 0xFFF;
            }
        }
        out << Clock::WallMs() << '\t' << plugin << '\t' << std::format("{:06X}", local) << '\t'
            << std::format("{:08X}", formID) << '\t' << stage << '\t' << static_cast<int>(item) << '\n';
        out.flush();
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESQuestStageEvent* event, RE::BSTEventSource<RE::TESQuestStageEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        AppendQuestStageLog(event->formID, event->stage, event->unk0E);
        PushEvent("quest_stage", {
            {"questFormId", std::format("{:08X}", event->formID)},
            {"questName", GetFormName(event->formID)},
            {"stage", event->stage}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESQuestStartStopEvent* event, RE::BSTEventSource<RE::TESQuestStartStopEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        PushEvent("quest_start_stop", {
            {"questFormId", std::format("{:08X}", event->formID)},
            {"questName", GetFormName(event->formID)},
            {"started", event->started}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESActorLocationChangeEvent* event, RE::BSTEventSource<RE::TESActorLocationChangeEvent>*) {
        if (!event || !event->actor) return RE::BSEventNotifyControl::kContinue;
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (event->actor.get() != player) return RE::BSEventNotifyControl::kContinue;

        PushEvent("location_change", {
            {"oldLocation", event->oldLoc ? event->oldLoc->GetName() : "none"},
            {"newLocation", event->newLoc ? event->newLoc->GetName() : "none"}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESCellFullyLoadedEvent* event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) {
        if (!event || !event->cell) return RE::BSEventNotifyControl::kContinue;
        PushEvent("cell_loaded", {
            {"cellName", event->cell->GetName() ? event->cell->GetName() : "unnamed"},
            {"cellFormId", std::format("{:08X}", event->cell->GetFormID())}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESContainerChangedEvent* event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        if (event->newContainer != 0x14 && event->oldContainer != 0x14) return RE::BSEventNotifyControl::kContinue;

        PushEvent("inventory_change", {
            {"item", GetFormName(event->baseObj)},
            {"itemFormId", std::format("{:08X}", event->baseObj)},
            {"count", event->itemCount},
            {"gained", event->newContainer == 0x14}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESEquipEvent* event, RE::BSTEventSource<RE::TESEquipEvent>*) {
        if (!event || !event->actor) return RE::BSEventNotifyControl::kContinue;
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (event->actor.get() != player) return RE::BSEventNotifyControl::kContinue;

        PushEvent("equip", {
            {"item", GetFormName(event->baseObject)},
            {"itemFormId", std::format("{:08X}", event->baseObject)},
            {"equipped", event->equipped}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESHitEvent* event, RE::BSTEventSource<RE::TESHitEvent>*) {
        if (!event || !event->target) return RE::BSEventNotifyControl::kContinue;
        auto* player = RE::PlayerCharacter::GetSingleton();

        auto* target = event->target.get();
        auto* attacker = event->cause ? event->cause.get() : nullptr;

        // Determine relationship to player for clarity
        bool targetIsPlayer = (target == player);
        bool attackerIsPlayer = (attacker == player);

        // Check if target or attacker is a teammate/follower
        bool targetIsTeammate = false;
        bool attackerIsTeammate = false;
        if (target && !targetIsPlayer) {
            auto* targetActor = target->As<RE::Actor>();
            if (targetActor) targetIsTeammate = targetActor->IsPlayerTeammate();
        }
        if (attacker && !attackerIsPlayer) {
            auto* attackerActor = attacker->As<RE::Actor>();
            if (attackerActor) attackerIsTeammate = attackerActor->IsPlayerTeammate();
        }

        // Only track hits involving the player or their followers
        if (!targetIsPlayer && !attackerIsPlayer && !targetIsTeammate && !attackerIsTeammate)
            return RE::BSEventNotifyControl::kContinue;

        // Build a clear description of who hit whom
        std::string targetRole = targetIsPlayer ? "player" : (targetIsTeammate ? "follower" : "other");
        std::string attackerRole = attackerIsPlayer ? "player" : (attackerIsTeammate ? "follower" : "other");

        PushEvent("hit", {
            {"targetName", GetRefName(target)},
            {"targetRefId", std::format("{:08X}", target->GetFormID())},
            {"targetRole", targetRole},
            {"attackerName", attacker ? GetRefName(attacker) : "none"},
            {"attackerRefId", attacker ? std::format("{:08X}", attacker->GetFormID()) : ""},
            {"attackerRole", attackerRole},
            {"weaponFormId", std::format("{:08X}", event->source)},
            {"weaponName", GetFormName(event->source)}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESSpellCastEvent* event, RE::BSTEventSource<RE::TESSpellCastEvent>*) {
        if (!event || !event->object) return RE::BSEventNotifyControl::kContinue;
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (event->object.get() != player) return RE::BSEventNotifyControl::kContinue;

        PushEvent("spell_cast", {
            {"spell", GetFormName(event->spell)},
            {"spellFormId", std::format("{:08X}", event->spell)}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESActivateEvent* event, RE::BSTEventSource<RE::TESActivateEvent>*) {
        if (!event || !event->actionRef) return RE::BSEventNotifyControl::kContinue;
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (event->actionRef.get() != player) return RE::BSEventNotifyControl::kContinue;

        PushEvent("activate", {
            {"object", event->objectActivated ? GetRefName(event->objectActivated.get()) : "unknown"},
            {"objectFormId", event->objectActivated ? std::format("{:08X}", event->objectActivated->GetFormID()) : ""}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESOpenCloseEvent* event, RE::BSTEventSource<RE::TESOpenCloseEvent>*) {
        if (!event || !event->ref) return RE::BSEventNotifyControl::kContinue;
        PushEvent("open_close", {
            {"object", GetRefName(event->ref.get())},
            {"opened", event->opened}
        });
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESSleepStopEvent* event, RE::BSTEventSource<RE::TESSleepStopEvent>*) {
        PushEvent("sleep_ended", {{"interrupted", event ? event->interrupted : false}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESWaitStopEvent* event, RE::BSTEventSource<RE::TESWaitStopEvent>*) {
        PushEvent("wait_ended", {{"interrupted", event ? event->interrupted : false}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESFastTravelEndEvent* event, RE::BSTEventSource<RE::TESFastTravelEndEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        PushEvent("fast_travel", {{"travelTimeHours", event->fastTravelEndHours}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESLockChangedEvent* event, RE::BSTEventSource<RE::TESLockChangedEvent>*) {
        if (!event || !event->lockedObject) return RE::BSEventNotifyControl::kContinue;
        PushEvent("lock_changed", {{"object", GetRefName(event->lockedObject.get())}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESTrackedStatsEvent* event, RE::BSTEventSource<RE::TESTrackedStatsEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        PushEvent("stat_change", {{"stat", event->stat.c_str()}, {"value", event->value}});
        return RE::BSEventNotifyControl::kContinue;
    }

    // ==================== event sinks ====================
    // The high-volume ones carry hex FormIDs only (no name lookup) because they fire hundreds of times per cell load.

    static std::string Hex(RE::FormID a_id) { return std::format("{:08X}", a_id); }
    static std::string RefHex(const RE::NiPointer<RE::TESObjectREFR>& a_ref) { return a_ref ? Hex(a_ref->GetFormID()) : "none"; }

    namespace {
        std::uint64_t NowMs() {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        }
        std::atomic<bool> g_loadingScreen{ false };
        std::atomic<std::uint32_t> g_loadingChanges{ 0 };
        std::atomic<bool> g_loadingMenu{ false };     // the menu itself, by its own events only
        std::atomic<int> g_gameLoads{ 0 };
        std::atomic<std::uint64_t> g_loadDone{ 0 };   // NowMs() of the last finished save load
    }
    bool EventSystem::LoadingScreenActive() { return g_loadingScreen.load(std::memory_order_acquire); }
    bool EventSystem::LoadingScreenShown() {
        // 15 s after a finished load an open menu means its close was missed
        return g_loadingMenu.load(std::memory_order_acquire) && (LoadingScreenActive() || NowMs() - g_loadDone.load(std::memory_order_acquire) < 15000);
    }
    std::uint32_t EventSystem::LoadingScreenChanges() { return g_loadingChanges.load(std::memory_order_acquire); }
    int EventSystem::GameLoads() { return g_gameLoads.load(std::memory_order_acquire); }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESLoadGameEvent*, RE::BSTEventSource<RE::TESLoadGameEvent>*) {
        // a StopRunaway block lasts until the next load, and StackReport's history restarts on a new load
        ScriptStats::ClearBlocks();
        g_gameLoads.fetch_add(1, std::memory_order_acq_rel);
        // a missed Loading Menu close used to leave the flag stuck (every gated action blocked). A
        // finished save load clears it. Clearing early is safe: the game-thread check and its timeout still apply.
        g_loadingScreen.store(false, std::memory_order_release);
        g_loadDone.store(NowMs(), std::memory_order_release);
        PushEvent("load_game", json::object());
        return RE::BSEventNotifyControl::kContinue;
    }

    // The loading screen as the menu events tell it, so the pipe thread can answer while the game thread is busy loading
    namespace {
        std::mutex g_loadingLock;
        std::uint64_t g_loadingSince = 0;   // NowMs(); 0 = none up
        std::uint64_t g_loadingEnded = 0;
        std::string g_loadingTo;

        void NoteLoadingScreen(bool opening) {
            std::string to;
            if (auto* player = opening ? RE::PlayerCharacter::GetSingleton() : nullptr) {
                const auto& target = player->GetPlayerRuntimeData().queuedTargetLoc;
                const RE::TESForm* form = !target.isValid ? nullptr : target.interior ? static_cast<const RE::TESForm*>(target.interior) : target.world;
                if (form) {
                    const char* id = form->GetFormEditorID();
                    to = id && *id ? std::string(id) : std::format("{:08X}", form->GetFormID());
                }
            }
            std::scoped_lock lock(g_loadingLock);
            if (opening) {
                g_loadingSince = NowMs();
                g_loadingTo = std::move(to);
            } else {
                g_loadingSince = 0;
                g_loadingEnded = NowMs();
            }
        }
    }

    json EventSystem::LoadingState() {
        std::scoped_lock lock(g_loadingLock);
        const auto now = NowMs();
        // The gate above clears when a save has loaded, a moment before the screen closes: the screen still
        // counts as up for 15 s after that. Past it the close was missed.
        const bool up = g_loadingSince != 0 && (LoadingScreenActive() || now - g_loadDone.load(std::memory_order_acquire) < 15000);
        json out{{"loading", up}};
        if (up) {
            out["forSeconds"] = (now - g_loadingSince) / 1000.0;
            if (!g_loadingTo.empty()) out["to"] = g_loadingTo;
        } else if (g_loadingEnded) {
            out["lastEndedSecondsAgo"] = (now - g_loadingEnded) / 1000.0;
        }
        return out;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::MenuOpenCloseEvent* event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        if (event->menuName == RE::LoadingMenu::MENU_NAME) {
            g_loadingScreen.store(event->opening, std::memory_order_release);
            g_loadingMenu.store(event->opening, std::memory_order_release);
            g_loadingChanges.fetch_add(1, std::memory_order_acq_rel);
            NoteLoadingScreen(event->opening);
        } else if (event->menuName == RE::MainMenu::MENU_NAME && event->opening) {
            g_loadingMenu.store(false, std::memory_order_release);
            g_loadingScreen.store(false, std::memory_order_release);   // back at the main menu = not loading
            HostLogic::GameEvent(kLogicMainMenu);   // live ref edits go back while the old game still owns them
        }
        PushEvent("menu", {{"menu", event->menuName.c_str()}, {"opening", event->opening}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESObjectLoadedEvent* event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        PushEvent("object_loaded", {{"formId", Hex(event->formID)}, {"loaded", event->loaded}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESCellAttachDetachEvent* event, RE::BSTEventSource<RE::TESCellAttachDetachEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        PushEvent("cell_attach", {{"refId", RefHex(event->reference)}, {"attached", event->attached}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESMagicEffectApplyEvent* event, RE::BSTEventSource<RE::TESMagicEffectApplyEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        PushEvent("magic_effect_apply", {{"target", RefHex(event->target)}, {"caster", RefHex(event->caster)},
                                         {"effect", Hex(event->magicEffect)}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESFormDeleteEvent* event, RE::BSTEventSource<RE::TESFormDeleteEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        PushEvent("form_delete", {{"formId", Hex(event->formID)}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESResetEvent* event, RE::BSTEventSource<RE::TESResetEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        PushEvent("reset", {{"refId", RefHex(event->object)}});
        return RE::BSEventNotifyControl::kContinue;
    }

    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::TESSwitchRaceCompleteEvent* event, RE::BSTEventSource<RE::TESSwitchRaceCompleteEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        PushEvent("race_switch", {{"refId", RefHex(event->subject)}});
        return RE::BSEventNotifyControl::kContinue;
    }

    // a timestamped movement trace (who stepped, where, which footstep tag) for the Recorder.
    // the sender holds the footstep source's spinlock and may be an animation worker, and PushEvent
    // can wait on the Recorder's disk writes. So the sink only copies the handle and tag and hands them to the game
    // thread, where the actor is resolved and the event pushed like every other one.
    RE::BSEventNotifyControl EventSystem::ProcessEvent(const RE::BGSFootstepEvent* event, RE::BSTEventSource<RE::BGSFootstepEvent>*) {
        if (!event) return RE::BSEventNotifyControl::kContinue;
        auto* tasks = SKSE::GetTaskInterface();
        if (!tasks) return RE::BSEventNotifyControl::kContinue;
        const RE::ActorHandle handle = event->actor;
        std::string tag = event->tag.c_str() ? event->tag.c_str() : "";
        tasks->AddTask([this, handle, tag = std::move(tag)]() {
            auto actor = handle.get();
            if (!actor) return;
            const auto pos = actor->GetPosition();
            PushEvent("footstep", {{"refId", Hex(actor->GetFormID())}, {"tag", tag},
                                   {"x", pos.x}, {"y", pos.y}, {"z", pos.z}});
        });
        return RE::BSEventNotifyControl::kContinue;
    }

}
