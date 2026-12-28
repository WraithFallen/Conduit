#pragma once

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <nlohmann/json.hpp>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <queue>
#include <string>

namespace Conduit {

    using json = nlohmann::json;

    // Collects game events and queues them for push to the pipe client.
    class EventSystem :
        public RE::BSTEventSink<RE::TESCombatEvent>,
        public RE::BSTEventSink<RE::TESDeathEvent>,
        public RE::BSTEventSink<RE::TESQuestStageEvent>,
        public RE::BSTEventSink<RE::TESQuestStartStopEvent>,
        public RE::BSTEventSink<RE::TESActorLocationChangeEvent>,
        public RE::BSTEventSink<RE::TESCellFullyLoadedEvent>,
        public RE::BSTEventSink<RE::TESContainerChangedEvent>,
        public RE::BSTEventSink<RE::TESEquipEvent>,
        public RE::BSTEventSink<RE::TESHitEvent>,
        public RE::BSTEventSink<RE::TESSpellCastEvent>,
        public RE::BSTEventSink<RE::TESActivateEvent>,
        public RE::BSTEventSink<RE::TESOpenCloseEvent>,
        public RE::BSTEventSink<RE::TESSleepStopEvent>,
        public RE::BSTEventSink<RE::TESWaitStopEvent>,
        public RE::BSTEventSink<RE::TESFastTravelEndEvent>,
        public RE::BSTEventSink<RE::TESLockChangedEvent>,
        public RE::BSTEventSink<RE::TESTrackedStatsEvent>,
        // load, menus, 3D load, cell attach, effect apply, form delete, reset, race switch
        public RE::BSTEventSink<RE::TESLoadGameEvent>,
        public RE::BSTEventSink<RE::MenuOpenCloseEvent>,
        public RE::BSTEventSink<RE::TESObjectLoadedEvent>,
        public RE::BSTEventSink<RE::TESCellAttachDetachEvent>,
        public RE::BSTEventSink<RE::TESMagicEffectApplyEvent>,
        public RE::BSTEventSink<RE::TESFormDeleteEvent>,
        public RE::BSTEventSink<RE::TESResetEvent>,
        public RE::BSTEventSink<RE::TESSwitchRaceCompleteEvent>,
        // the engine's footstep source, a plain sink with no hook (as Trails does)
        public RE::BSTEventSink<RE::BGSFootstepEvent>
    {
    public:
        static EventSystem& GetSingleton();

        // (upstream HostCore LoadingScreenWatcher): true while the Loading Menu is open, set from the
        // menu sink and read from the pipe thread, so get_game_safety can answer during a load instead of timing out
        // on a game thread that is busy loading.
        static bool LoadingScreenActive();
        static bool LoadingScreenShown();              // host only: until the screen is really gone; the gate above opens a moment earlier
        static std::uint32_t LoadingScreenChanges();   // openings and closings so far: one frame can hold a whole load

        // finished game loads since the DLL loaded (ping reports it; StackReport resets its history on change).
        static int GameLoads();
        static json LoadingState();   // host only; the logic side asks for the host service "loading_state"

        void Register();
        void Unregister();

        std::vector<json> DrainEvents();
        json GetMutedSummary();  // Returns counts of suppressed events
        bool HasEvents() const;

        // sequence number of the newest event of ANY kind (muted ones included); dropped = queued events lost to
        // the MAX_QUEUE_SIZE cap, since the last call (reset) and in total.
        std::uint64_t CurrentSeq() const;
        json TakeDropped();

        // block until an event of `a_type` whose data fields equal every key in `a_match` (string compare) arrives
        // with seq > a_sinceSeq, or until a_timeoutMs. Sees MUTED events too (cell_loaded, object_loaded, ...), from a
        // ring of the last kRingSize events. Returns {matched, event?, seq, waitedMs, ringOverrun}.
        json WaitFor(const std::string& a_type, const json& a_match, std::uint64_t a_sinceSeq, int a_timeoutMs);

    protected:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESCombatEvent* event, RE::BSTEventSource<RE::TESCombatEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* event, RE::BSTEventSource<RE::TESDeathEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESQuestStageEvent* event, RE::BSTEventSource<RE::TESQuestStageEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESQuestStartStopEvent* event, RE::BSTEventSource<RE::TESQuestStartStopEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESActorLocationChangeEvent* event, RE::BSTEventSource<RE::TESActorLocationChangeEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent* event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* event, RE::BSTEventSource<RE::TESEquipEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* event, RE::BSTEventSource<RE::TESHitEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* event, RE::BSTEventSource<RE::TESSpellCastEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* event, RE::BSTEventSource<RE::TESActivateEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESOpenCloseEvent* event, RE::BSTEventSource<RE::TESOpenCloseEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESSleepStopEvent* event, RE::BSTEventSource<RE::TESSleepStopEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESWaitStopEvent* event, RE::BSTEventSource<RE::TESWaitStopEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESFastTravelEndEvent* event, RE::BSTEventSource<RE::TESFastTravelEndEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESLockChangedEvent* event, RE::BSTEventSource<RE::TESLockChangedEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESTrackedStatsEvent* event, RE::BSTEventSource<RE::TESTrackedStatsEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESLoadGameEvent* event, RE::BSTEventSource<RE::TESLoadGameEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESCellAttachDetachEvent* event, RE::BSTEventSource<RE::TESCellAttachDetachEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESMagicEffectApplyEvent* event, RE::BSTEventSource<RE::TESMagicEffectApplyEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESFormDeleteEvent* event, RE::BSTEventSource<RE::TESFormDeleteEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESResetEvent* event, RE::BSTEventSource<RE::TESResetEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::TESSwitchRaceCompleteEvent* event, RE::BSTEventSource<RE::TESSwitchRaceCompleteEvent>*) override;
        RE::BSEventNotifyControl ProcessEvent(const RE::BGSFootstepEvent* event, RE::BSTEventSource<RE::BGSFootstepEvent>*) override;

    private:
        EventSystem() = default;
        void PushEvent(const std::string& eventType, json data);

        mutable std::mutex _mutex;
        std::condition_variable _cv;   // notified on every event while a wait_for is active
        std::queue<json> _eventQueue;
        // last kRingSize events of every kind, muted included. seq and type are plain fields beside the
        // payload, so WaitFor indexes the ring by seq and rejects on type without a keyed JSON lookup per entry.
        struct RingEntry { std::uint64_t seq; std::string type; json ev; };
        std::deque<RingEntry> _ring;
        std::unordered_map<std::string, int> _mutedCounts;
        std::uint64_t _seq = 0;
        std::uint64_t _dropped = 0, _droppedTotal = 0;
        int _waiters = 0;
        int _footstepWaiters = 0;   // footsteps enter the wait_for ring only while one is waited for
        static constexpr size_t MAX_QUEUE_SIZE = 500;
        static constexpr size_t kRingSize = 2048;
    };

}
