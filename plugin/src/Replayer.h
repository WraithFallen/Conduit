#pragma once

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Conduit {

    using json = nlohmann::json;

    // Vahlok Recorder R2: POSE-ONLY replay of a vahlok-recording-1 file. It drives the
    // player's position and rotation (and first/third person) from the recorded samples on the recording's own clock,
    // interpolating between samples, with movement and looking controls disabled for the run. It replays ONE continuous
    // segment: the samples up to the first worldspace (or interior-cell) change, and it stops the moment the player is
    // anywhere else. It refuses a different game version or load order unless forced, and a start away
    // from the entry's worldspace/cell always.
    //
    // Output: `<recording>.replay-<ms>.jsonl` (vahlok-replay-1): a header, one {"t":"r"} row per applied step with the
    // pose it wanted and the pose (position + pitch/yaw) the engine actually held from the previous step (R5 compares
    // these across runs), and a footer. The replay clock HOLDS while the game is paused, and advances at most MaxStepMs
    // per step, so a game-thread stall stretches the route instead of skipping it.
    //
    // Threading: game state is touched only in game-thread tasks; controls are taken by the FIRST
    // Apply of a live session (so a timed-out preflight cannot take them); the loop thread performs its own stop (no
    // detached threads); file writes happen outside the state mutex, so the game thread never waits on disk.
    class Replayer {
    public:
        static Replayer& Get();
        ~Replayer();

        // a_mode "pose" or "input": input mode snaps the player to the first pose once, then re-sends the
        // recorded input events (buttons, mouse, thumbsticks) into BSInputDeviceManager on the recording clock, so the
        // game's own movement, combat and menus reproduce; each row logs where the player IS vs where the original run
        // WAS at that moment (the divergence). Input mode does not take the controls and does not hold on pause (the
        // recorded inputs are what open and close the menus); the user must keep hands off.
        json Start(const std::string& a_path, double a_speed, bool a_force, const std::string& a_mode,
                   const std::string& a_out = {});   // a_out: write the replay file here (else beside the recording)
        json Stop(const std::string& a_reason = "stopped");
        json Status() const;
        bool Active() const noexcept { return _active.load(std::memory_order_acquire); }

        struct Pose {
            double ms = 0;            // since the first replayed sample, on the recording clock
            float x = 0, y = 0, z = 0, rx = 0, rz = 0;
            int fp = -1;              // 1 first person, 0 third, -1 unknown
            std::uint32_t src = 0;    // index among the file's samples
        };

        struct InputEv {             // one recorded {"t":"i"} line
            double ms = 0;
            int dev = 0, type = 0;   // INPUT_DEVICE, INPUT_EVENT_TYPE
            std::uint32_t id = 0;
            bool hasId = false;
            std::string user;
            float v = 0, held = 0, x = 0, y = 0;
            std::int32_t dx = 0, dy = 0;
        };

    private:
        Replayer() = default;
        void SendInputs(double a_toMs);        // game thread: every recorded input due by a_toMs, as one chain
        void ReleaseHeldLocked();              // key-ups for every button still down, at the end
        struct MenuEv { double ms; std::string menu; bool open; };   // the recording's own menu timeline
        void Loop(std::uint64_t a_session);
        void Apply(std::uint64_t a_session);   // game thread (an SKSE task)
        void Flush();                          // writes _buffer outside _mutex
        json Finalize(const std::string& a_reason);   // after _active went false: controls, footer, close
        void RequestStop(const char* a_reason);

        std::mutex _lifecycle;
        std::atomic<bool> _active{false};
        std::atomic<std::uint64_t> _session{0};
        std::atomic<int> _pending{0};
        std::atomic<bool> _stopRequested{false};
        std::mutex _fileMutex;                // serialises WriteFile; never held with _mutex by the game thread
        mutable std::mutex _mutex;            // guards everything below
        std::vector<Pose> _poses;
        std::vector<InputEv> _inputs;
        std::size_t _cursor = 0, _inCursor = 0;
        bool _inputMode = false, _snapped = false;
        std::uint64_t _sentInputs = 0, _droppedInputs = 0, _releasedAtEnd = 0;
        std::map<std::pair<int, std::uint32_t>, InputEv> _held;
        std::vector<MenuEv> _menus;
        std::size_t _menuCursor = 0;
        std::map<std::string, std::pair<bool, double>> _menuState;   // recorded open state + since (replay ms)
        double _errTime = 0;                  // err is weighted by replay-clock time, not by step count
        double _playMs = 0, _speed = 1.0;
        std::uint64_t _lastTick = 0, _heldMs = 0, _mixedMs = 0, _stretchedMs = 0, _applied = 0;
        bool _lastPaused = false, _haveWant = false;
        float _want[5]{};
        double _errSum = 0, _errMax = 0;
        int _lastFp = -1;
        bool _controlsTaken = false;
        std::uint32_t _controlsWere[2]{};   // the enabled controls and the stored copy, as they were
        std::string _ws, _cell;               // the segment's location
        std::string _path, _outPath, _buffer, _stopReason, _pendingReason, _segmentNote, _writeError;
        void* _file = nullptr;                // HANDLE
        std::thread _thread;
    };

}
