#include "FrameTimes.h"
#include "EventSystem.h"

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

        struct Frame { std::uint32_t totalUs, presentUs; bool loading; };

        std::atomic<Present_t> g_original{nullptr};
        std::atomic<void*> g_chain{nullptr};
        std::atomic<bool> g_on{false};
        std::atomic<bool> g_noVsync{false};
        std::mutex g_mx;                    // everything below
        std::vector<Frame> g_frames;        // capacity set at Start, so the game thread never allocates
        std::uint64_t g_skipped = 0;        // frames after the room was used up
        Clock::time_point g_last{};
        std::atomic<Clock::rep> g_until{0};   // a run nobody stopped ends here, so vsync never stays off
        std::uint32_t g_thread = 0, g_interval = 0, g_intervalChanges = 0, g_loads = 0;

        std::int32_t Present(void* chain, std::uint32_t interval, std::uint32_t flags) {
            const auto original = g_original.load(std::memory_order_acquire);
            if (!g_on.load(std::memory_order_acquire) || (flags & kPresentTest) || chain != g_chain.load(std::memory_order_relaxed))
                return original(chain, interval, flags);
            const auto before = Clock::now();
            if (before.time_since_epoch().count() > g_until.load(std::memory_order_relaxed)) {
                g_on.store(false, std::memory_order_release);
                SKSE::log::warn("frame times: a measurement was never stopped; ended by itself");
                return original(chain, interval, flags);
            }
            const std::int32_t hr = original(chain, g_noVsync.load(std::memory_order_relaxed) ? 0 : interval, flags);
            const auto after = Clock::now();
            std::lock_guard lk(g_mx);
            if (!g_on.load(std::memory_order_relaxed)) return hr;
            const auto us = [](auto d) { return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(d).count()); };
            const std::uint32_t loads = EventSystem::LoadingScreenChanges();
            if (g_last != Clock::time_point{}) {
                if (g_frames.size() < g_frames.capacity()) g_frames.push_back({us(after - g_last), us(after - before), EventSystem::LoadingScreenActive() || loads != g_loads});
                else ++g_skipped;
                if (interval != g_interval) ++g_intervalChanges;
            }
            g_last = after;
            g_loads = loads;
            g_interval = interval;
            g_thread = REX::W32::GetCurrentThreadId();
            return hr;
        }

        std::string Install() {
            auto* data = RE::BSGraphics::Renderer::GetRendererData();
            void* chain = data ? data->renderWindows[0].swapChain : nullptr;
            if (!chain) return "the game has no swap chain yet";
            g_chain.store(chain, std::memory_order_relaxed);
            if (g_original.load(std::memory_order_acquire)) return {};
            auto* slot = *reinterpret_cast<void***>(chain) + kPresentSlot;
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

    json Start(const json& args) {
        const double seconds = std::clamp(args.value("seconds", 60.0), 1.0, 900.0);
        std::lock_guard lk(g_mx);
        if (const auto why = Install(); !why.empty()) return {{"error", why}};
        g_on.store(false);
        std::vector<Frame>().swap(g_frames);
        g_frames.reserve(static_cast<std::size_t>(seconds * 500) + 1000);
        g_skipped = 0;
        g_last = {};
        g_until.store((Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds + 10))).time_since_epoch().count());
        g_intervalChanges = 0;
        g_noVsync.store(args.value("noVsync", false));
        g_on.store(true, std::memory_order_release);
        return {{"started", true}};
    }

    json Stop() {
        g_on.store(false, std::memory_order_release);
        std::lock_guard lk(g_mx);
        json total = json::array(), present = json::array(), loading = json::array();
        for (std::size_t i = 0; i < g_frames.size(); ++i) {
            total.push_back(g_frames[i].totalUs);
            present.push_back(g_frames[i].presentUs);
            if (g_frames[i].loading) loading.push_back(i);
        }
        json out = {{"frameUs", std::move(total)}, {"presentUs", std::move(present)}, {"loadingFrames", std::move(loading)},
                    {"skipped", g_skipped}, {"presentThread", g_thread}, {"syncInterval", g_interval}, {"syncIntervalChanges", g_intervalChanges}};
        std::vector<Frame>().swap(g_frames);
        return out;
    }
}
