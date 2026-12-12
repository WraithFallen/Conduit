#pragma once

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace Conduit {

    using json = nlohmann::json;

    // Vahlok Recorder R1. READ-ONLY: it
    // samples the player's pose and camera on the game thread every intervalMs, records every input event (buttons,
    // mouse, thumbsticks) and every Conduit event (menus, cells, loads...), all on the shared clock (tick + wall), and
    // writes `vahlok-recording-1` JSON lines: one header (the entry manifest), then {"t":"s"} samples, {"t":"i"} inputs,
    // {"t":"e"} events, and a footer whose counts equal the lines written. Lines are in APPEND order; each carries its
    // own tick, and readers order by tick (a producer can stamp before another appends).
    class Recorder {
    public:
        static Recorder& Get();
        ~Recorder();                         // never destroy joinable threads at process exit

        json Start(const std::string& a_path, int a_intervalMs, int a_maxMinutes, const std::string& a_entrySave);
        json Stop(const std::string& a_reason = "stopped");
        json Status() const;
        bool Active() const noexcept { return _active.load(std::memory_order_acquire); }

        void OnEvent(const json& a_event);   // EventSystem::PushEvent and the input sink, when Active()
        // the form-lookup half (OwnersFor, any thread, no lock) and the cheap append
        // (OnEventWithOwners) are split, so EventSystem does the lookups BEFORE its lock and appends inside it, which
        // keeps recording lines in seq order (oculory.py ties on line order; Replayer reads menu events in file order).
        static json OwnersFor(const json& a_data);
        void OnEventWithOwners(const json& a_event, json a_owners);
        void RegisterInputSink();            // kDataLoaded
        static std::uint64_t LoadOrderHash(std::uint32_t& a_count);   // game thread; the replayer checks it

    private:
        Recorder() = default;
        void Sample(std::uint64_t a_session); // game thread (an SKSE task); ignored unless a_session is current
        void SamplerLoop(std::uint64_t a_session);
        void WriterLoop();
        bool FlushLocked(std::string& a_out); // writes a_out; on a short/failed write keeps the rest
        void RequestStop(const char* a_reason);

        std::mutex _lifecycle;               // Start and Stop are whole critical sections
        std::atomic<bool> _active{false};
        std::atomic<std::uint64_t> _session{0};
        std::atomic<int> _pending{0};        // queued Sample tasks (capped)
        mutable std::mutex _mutex;           // guards everything below
        bool _open = false;                  // appends are accepted only while open (checked under _mutex)
        std::string _buffer, _path, _stopReason, _writeError;
        std::uint64_t _samples = 0, _inputs = 0, _events = 0, _bytes = 0, _unwritten = 0;
        // the pending buffer was unbounded, so a stalled or failing disk grew memory for the
        // whole recording. Past this size new lines are DROPPED and counted; the footer and Status report the count.
        static constexpr std::size_t kMaxPendingBytes = 32u << 20;
        std::uint64_t _dropped = 0;
        // a STRICT cap: the line about to be appended must fit too (a huge payload cannot overshoot)
        bool Room(std::size_t a_line) const { return _buffer.size() + a_line <= kMaxPendingBytes; }   // holds _mutex
        std::uint64_t _startTick = 0, _deadlineTick = 0;
        int _intervalMs = 50;
        std::thread _sampler, _writer;
        void* _file = nullptr;               // HANDLE; windows.h stays in the .cpp
    };

}
