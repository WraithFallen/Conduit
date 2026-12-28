#include "FrameTimes.h"
#include "EventSystem.h"
#include "PerfMath.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

// The slot is IDXGISwapChain::Present (index 8) in the table of the object the GAME holds, so ENB's wrapper and a
// limiter that patches the game's call stay inside or outside the measurement as they are in play: the time in Present
// covers ENB's end-of-frame work, the driver and the wait for the monitor; a limiter that sleeps before calling it is
// part of the frame but not of Present.
namespace Conduit::FrameTimes {
    namespace {
        using Clock = std::chrono::steady_clock;
        using Present_t = std::int32_t (*)(void*, std::uint32_t, std::uint32_t);
        constexpr std::size_t kPresentSlot = 8;
        constexpr std::uint32_t kPresentTest = 1;   // DXGI_PRESENT_TEST: asks, shows nothing

        std::atomic<Present_t> g_original{nullptr};
        std::atomic<void*> g_chain{nullptr};
        std::atomic<bool> g_on{false};
        std::atomic<bool> g_noVsync{false};
        std::atomic<std::uint32_t> g_run{0};  // a call that began in an older run does not count for this one
        std::atomic<Clock::rep> g_until{0};   // a run nobody stopped ends here, so vsync never stays off
        void* g_slot = nullptr;
        std::mutex g_mx;                      // the two below
        PerfMath::FrameLog g_log;
        std::uint32_t g_thread = 0;

        std::int32_t Present(void* chain, std::uint32_t interval, std::uint32_t flags) {
            const auto original = g_original.load(std::memory_order_acquire);
            if (!g_on.load(std::memory_order_acquire) || (flags & kPresentTest) || chain != g_chain.load(std::memory_order_relaxed))
                return original(chain, interval, flags);
            const auto run = g_run.load(std::memory_order_acquire);
            const auto before = Clock::now();
            if (before.time_since_epoch().count() > g_until.load(std::memory_order_acquire)) {
                std::lock_guard lk(g_mx);
                if (run == g_run.load(std::memory_order_relaxed)) g_on.store(false, std::memory_order_release);
                return original(chain, interval, flags);
            }
            const std::int32_t hr = original(chain, g_noVsync.load(std::memory_order_relaxed) ? 0 : interval, flags);
            const auto after = Clock::now();
            std::lock_guard lk(g_mx);
            if (!g_on.load(std::memory_order_relaxed) || run != g_run.load(std::memory_order_relaxed)) return hr;
            g_log.Add(before, after, hr, interval, EventSystem::LoadingScreenShown(), EventSystem::LoadingScreenChanges());
            g_thread = REX::W32::GetCurrentThreadId();
            return hr;
        }

        std::string Install() {
            auto* data = RE::BSGraphics::Renderer::GetRendererData();
            void* chain = data ? data->renderWindows[0].swapChain : nullptr;
            if (!chain) return "the game has no swap chain yet";
            auto* slot = *reinterpret_cast<void***>(chain) + kPresentSlot;
            if (g_original.load(std::memory_order_acquire)) {
                if (slot != g_slot && *slot != reinterpret_cast<void*>(&Present)) return "the game's swap chain was replaced by another kind since the first measurement: restart the game to measure";
                g_chain.store(chain, std::memory_order_relaxed);
                return {};
            }
            g_slot = slot;
            g_chain.store(chain, std::memory_order_relaxed);
            std::uint32_t old = 0;
            if (!REX::W32::VirtualProtect(slot, sizeof(void*), 0x40 /*PAGE_EXECUTE_READWRITE*/, &old)) return "the swap chain's table cannot be written";
            g_original.store(reinterpret_cast<Present_t>(*slot), std::memory_order_release);   // before the game can reach us
            std::atomic_ref<void*>(*slot).store(reinterpret_cast<void*>(&Present), std::memory_order_release);
            REX::W32::VirtualProtect(slot, sizeof(void*), old, &old);
            SKSE::log::info("frame times: Present hooked (table slot {:X}, original {:X})", reinterpret_cast<std::uintptr_t>(slot),
                            reinterpret_cast<std::uintptr_t>(g_original.load()));
            return {};
        }
    }

    // The run is over by itself: its time is up, whether or not the game has shown a frame since
    static bool Expired() { return Clock::now().time_since_epoch().count() > g_until.load(std::memory_order_acquire); }

    json Start(const json& args) {
        const double seconds = std::clamp(args.value("seconds", 60.0), 1.0, 900.0);
        std::vector<PerfMath::Frame> old;   // freed after the lock
        std::lock_guard lk(g_mx);
        if (g_on.load() && !Expired()) return {{"error", "frames are being measured already"}};
        if (const auto why = Install(); !why.empty()) return {{"error", why}};
        g_on.store(false);
        old.swap(g_log.frames);
        g_log.Reset(static_cast<std::size_t>(seconds * 1000) + 1000);   // 12 MB at the most
        g_run.fetch_add(1);
        g_until.store((Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds))).time_since_epoch().count());
        g_noVsync.store(args.value("noVsync", false));
        g_on.store(true, std::memory_order_release);
        return {{"started", true}};
    }

    json State() {
        return {{"on", g_on.load(std::memory_order_acquire) && !Expired()}, {"loading", EventSystem::LoadingScreenShown()}, {"changes", EventSystem::LoadingScreenChanges()}};
    }

    json Stop() {
        PerfMath::FrameLog log;
        std::uint32_t thread;
        {   // the game waits for this lock when it shows a frame: only take the list, write it out after
            std::lock_guard lk(g_mx);
            g_on.store(false, std::memory_order_release);
            g_run.fetch_add(1);
            log = std::move(g_log);
            g_log = {};
            thread = g_thread;
        }
        json total = json::array(), present = json::array(), loading = json::array();
        for (std::size_t i = 0; i < log.frames.size(); ++i) {
            total.push_back(log.frames[i].totalUs);
            present.push_back(log.frames[i].presentUs);
            if (log.frames[i].loading) loading.push_back(i);
        }
        return {{"frameUs", std::move(total)}, {"presentUs", std::move(present)}, {"loadingFrames", std::move(loading)}, {"skipped", log.skipped},
                {"failed", log.failed}, {"occluded", log.occluded}, {"presentThread", thread}, {"syncInterval", log.interval}, {"syncIntervalChanges", log.intervalChanges}};
    }
}
