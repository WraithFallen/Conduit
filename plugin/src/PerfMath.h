#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

// What measure_performance decides, without the game or Windows, so test/test_tools.cpp can try the cases of.
namespace Conduit::PerfMath {
    // ---- the frames, as the game hands them over (host)
    struct Frame { std::uint32_t totalUs, presentUs; bool loading; };

    struct FrameLog {
        using Clock = std::chrono::steady_clock;
        std::vector<Frame> frames;   // room set at the start, so the game thread never allocates
        std::uint64_t skipped = 0, failed = 0, occluded = 0;
        std::uint32_t interval = 0, intervalChanges = 0, loads = 0;
        Clock::time_point last{};

        void Reset(std::size_t room) {
            *this = {};
            frames.reserve(room);
        }
        // before / after: round the call. hr: what it answered. loadsNow: loading screens opened and closed so far.
        void Add(Clock::time_point before, Clock::time_point after, std::int32_t hr, std::uint32_t sync, bool loading, std::uint32_t loadsNow) {
            if (hr < 0) { ++failed; return; }           // nothing was shown: the time belongs to the next frame that is
            if (hr == 0x087A0001) ++occluded;           // DXGI_STATUS_OCCLUDED: the window is covered or the screen is off
            const auto us = [](Clock::duration d) {
                return static_cast<std::uint32_t>(std::min<std::int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(d).count(), std::numeric_limits<std::uint32_t>::max()));
            };
            if (last != Clock::time_point{}) {
                if (frames.size() < frames.capacity()) frames.push_back({us(after - last), us(after - before), loading || loadsNow != loads});
                else ++skipped;
                if (sync != interval) ++intervalChanges;
            }
            last = after;
            loads = loadsNow;
            interval = sync;
        }
    };

    // ---- processor time. A number can be given to a new thread once the old one ended, so the start time is part of the name.
    using ThreadKey = std::pair<std::uint32_t, std::uint64_t>;   // id, created (100 ns)
    using Threads = std::map<ThreadKey, std::uint64_t>;          // -> 100 ns of processor time

    // Adds what each thread did between two readings. began: when the first was taken, on the clock of ThreadKey.
    // Returns how many threads could not be counted.
    inline int AddUse(Threads& sum, const Threads& was, const Threads& now, std::uint64_t began) {
        int unknown = 0;
        for (const auto& [key, t] : now) {
            const auto it = was.find(key);
            if (it == was.end() && key.second < began) { ++unknown; continue; }   // older than the first reading, which missed it
            const auto from = it == was.end() ? 0 : it->second;
            if (t < from) { ++unknown; continue; }
            sum[key] += t - from;
        }
        return unknown;
    }

    // ---- what holds the frame rate back
    struct In {
        std::size_t frames = 0;
        double fps = 0, median = 0, p5 = 0, p95 = 0;   // ms
        double presentShare = 0;                       // of the frame time
        double gpuGame = -1, gpuAll = -1;              // percent; below 0: Windows gave no number
        double main = 0, busiest = 0;                  // percent of a core
        double hz = 0;                                 // of the screen; 0: unknown
        int sync = 0;                                  // 0: does not wait for the screen
        bool syncChanged = false, asleep = false, incomplete = false;
    };
    struct Verdict { std::string limitedBy, why, likely; };   // likely: only with "unclear"

    // Pacing first: a held frame rate makes a busy card or thread look like the cause, or the other way round. Whatever the
    // numbers do not prove is "unclear", with the likely answer beside it and what would settle it.
    inline Verdict Judge(const In& i) {
        const bool card = i.gpuGame >= 93 || (i.gpuGame > 60 && i.gpuAll >= 97);
        const bool main = i.main >= 88, other = i.busiest >= 92;
        const std::string cardWhy = std::format("the card works {:.0f}% of the time for the game", i.gpuGame) +
                                    (i.gpuAll - i.gpuGame > 5 ? std::format(" and {:.0f}% for other programs", i.gpuAll - i.gpuGame) : "");
        // busy is not the same as "the one the others wait for": two full at once, or a worker thread, are only candidates
        const std::string full = card && main ? "graphics card and main thread, both full" : card ? "graphics card" : main ? "processor, main thread" : other ? "processor, another thread" : "";

        if (i.incomplete) return {"unclear", "the frames kept and the counters cover different times (a long hitch at the end, loading screens, or too many frames): measure again", full};
        if (i.syncChanged) return {"unclear", "vsync was switched during the sample: measure again", full};

        const double cap = i.sync > 0 && i.hz > 0 ? i.hz / i.sync : 0;
        const auto same = [](double a, double b) { return std::fabs(a / b - 1) < 0.02; };
        if (cap > 1 && i.median > 0 && (same(i.fps, cap) || same(1000 / i.median, cap))) {
            if (i.gpuGame < 0) return {"unclear", std::format("frames keep the screen's {:.0f}, but Windows gave no numbers for the graphics card: measure with vsync=off", cap), "monitor"};
            if (full.empty()) return {"monitor", (same(i.fps, cap) ? std::format("the frame rate is the {:.0f} of the screen (vsync)", cap)
                                                                    : std::format("most frames wait for the {:.0f} of the screen (vsync), the others miss a refresh or more: {:.0f} a second", cap, i.fps)) +
                                                 ", so the real cost is hidden: measure with vsync=off" +
                                                 (i.asleep ? ". The screen looks asleep: Windows then holds vsync at about 60" : ""), ""};
            return {"unclear", std::format("frames keep the screen's {:.0f} (vsync), and this is nearly full as well: {}. Measure with vsync=off", cap, full), "monitor"};
        }
        // Frames that all take the same time are timed by something, or the scene is very even. Work alone rarely repeats that exactly.
        const double spread = i.p95 - i.p5;
        const bool even = i.frames >= 60 && spread < std::max(i.median * 0.03, 0.1), nearlyEven = i.frames >= 60 && spread < i.median * 0.06;
        if (nearlyEven && !full.empty())
            return {"unclear", std::format("nearly every frame takes the same {:.2f} ms and this is full: {}. A frame limiter that waits by spinning, or a very even scene: "
                                           "turn the limiter off to know", i.median, full), full};
        if (even)
            return {"unclear", std::format("nearly every frame takes the same {:.2f} ms and {}, so something seems to hold the rate at {:.1f}. {}", i.median,
                        i.gpuGame < 0 ? "no thread is full (Windows gave no numbers for the graphics card)" : "nothing is full", 1000 / i.median,
                        i.presentShare > 0.2 ? "Much of the time goes where the picture is handed over: the driver, ENB or Windows" : "Little of it goes where the picture is handed over: a limiter inside the game's frame, as Display Tweaks has, fits"), "frame limiter"};
        if (i.gpuGame < 0) return {"unclear", "Windows gave no numbers for the graphics card", full};
        if (card && main) return {"unclear", cardWhy + std::format(" and the main thread is busy {:.0f}%: either can be the one the other waits for", i.main), full};
        if (card) return {"graphics card", cardWhy, ""};
        if (main) return {"processor, main thread", std::format("the game's main thread is busy {:.0f}% of the time while the card is at {:.0f}%", i.main, i.gpuGame), ""};
        if (other) return {"unclear", std::format("one other thread is busy {:.0f}% of the time (see cpu.busiest): the game may wait for it, or it works on its own", i.busiest), full};
        return {"unclear", std::format("neither is full (card {:.0f}%, main thread {:.0f}%): a frame limit, waiting on disk or another thread, or a mix that changes from moment to moment",
                                       i.gpuGame, i.main), ""};
    }
}
