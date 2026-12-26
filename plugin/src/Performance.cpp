// No game types here: this file needs the Windows headers CommonLib replaces.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <winternl.h>   // NTSTATUS, which the next one needs
#include <d3dkmthk.h>
#include <dwmapi.h>

#include "Performance.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace Conduit {
    nlohmann::json HostService(const char* name, const nlohmann::json& args);   // LogicSide.cpp
}

namespace Conduit::Performance {
    namespace {
        using Clock = std::chrono::steady_clock;
        using NodeKey = std::pair<std::uint64_t, ULONG>;   // adapter, engine

        // Windows' own count of how long each engine of the graphics card has worked, for the game and for everybody
        // (what Task Manager shows). Read at both ends of a sample, so it costs nothing in between.
        struct Gpu {
            struct Node { std::int64_t game = 0, all = 0; bool is3D = false; };
            std::map<NodeKey, Node> nodes;
            std::map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> memory;   // adapter -> used, budget
        };

        template <class T> T Gdi(const char* name) {
            static const HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
            return gdi ? reinterpret_cast<T>(GetProcAddress(gdi, name)) : nullptr;
        }

        Gpu ReadGpu() {
            static const auto enumAdapters = Gdi<decltype(&D3DKMTEnumAdapters2)>("D3DKMTEnumAdapters2");
            static const auto statistics = Gdi<decltype(&D3DKMTQueryStatistics)>("D3DKMTQueryStatistics");
            static const auto memoryInfo = Gdi<decltype(&D3DKMTQueryVideoMemoryInfo)>("D3DKMTQueryVideoMemoryInfo");
            static const auto adapterInfo = Gdi<decltype(&D3DKMTQueryAdapterInfo)>("D3DKMTQueryAdapterInfo");
            static const auto closeAdapter = Gdi<decltype(&D3DKMTCloseAdapter)>("D3DKMTCloseAdapter");
            Gpu out;
            if (!enumAdapters || !statistics || !closeAdapter) return out;
            D3DKMT_ADAPTERINFO infos[16]{};
            D3DKMT_ENUMADAPTERS2 e{};
            e.NumAdapters = 16;
            e.pAdapters = infos;
            if (enumAdapters(&e) < 0) return out;
            for (ULONG a = 0; a < e.NumAdapters; ++a) {
                const LUID luid = infos[a].AdapterLuid;
                const std::uint64_t id = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(luid.HighPart)) << 32) | luid.LowPart;
                D3DKMT_QUERYSTATISTICS q{};
                q.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
                q.AdapterLuid = luid;
                const ULONG count = statistics(&q) >= 0 ? std::min<ULONG>(q.QueryResult.AdapterInformation.NodeCount, 64) : 0;
                for (ULONG n = 0; n < count; ++n) {
                    Gpu::Node node;
                    D3DKMT_QUERYSTATISTICS p{};
                    p.Type = D3DKMT_QUERYSTATISTICS_PROCESS_NODE;
                    p.AdapterLuid = luid;
                    p.hProcess = GetCurrentProcess();
                    p.QueryProcessNode.NodeId = n;
                    if (statistics(&p) < 0) continue;
                    node.game = p.QueryResult.ProcessNodeInformation.RunningTime.QuadPart;
                    D3DKMT_QUERYSTATISTICS g{};
                    g.Type = D3DKMT_QUERYSTATISTICS_NODE;
                    g.AdapterLuid = luid;
                    g.QueryNode.NodeId = n;
                    if (statistics(&g) >= 0) node.all = g.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart;
                    if (adapterInfo) {
                        D3DKMT_NODEMETADATA meta{};
                        meta.NodeOrdinalAndAdapterIndex = n;
                        D3DKMT_QUERYADAPTERINFO i{};
                        i.hAdapter = infos[a].hAdapter;
                        i.Type = KMTQAITYPE_NODEMETADATA;
                        i.pPrivateDriverData = &meta;
                        i.PrivateDriverDataSize = sizeof(meta);
                        node.is3D = adapterInfo(&i) >= 0 && meta.NodeData.EngineType == DXGK_ENGINE_TYPE_3D;
                    }
                    out.nodes[{id, n}] = node;
                }
                if (memoryInfo) {
                    D3DKMT_QUERYVIDEOMEMORYINFO v{};
                    v.hAdapter = infos[a].hAdapter;
                    v.MemorySegmentGroup = D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL;
                    if (memoryInfo(&v) >= 0) out.memory[id] = {v.CurrentUsage, v.Budget};
                }
                D3DKMT_CLOSEADAPTER c{infos[a].hAdapter};
                closeAdapter(&c);
            }
            return out;
        }

        using Threads = std::map<DWORD, std::uint64_t>;   // id -> 100 ns of processor time

        Threads ReadThreads() {
            Threads out;
            const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap == INVALID_HANDLE_VALUE) return out;
            THREADENTRY32 te{sizeof(te)};
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
                if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
                const HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (!h) continue;
                FILETIME c, x, k, u;
                if (GetThreadTimes(h, &c, &x, &k, &u)) {
                    const auto v = [](const FILETIME& f) { return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
                    out[te.th32ThreadID] = v(k) + v(u);
                }
                CloseHandle(h);
            }
            CloseHandle(snap);
            return out;
        }

        // The thread's own name, else the module its code starts in: enough to tell cloth physics from the game.
        std::string ThreadName(DWORD id) {
            std::string out;
            const HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, id);
            if (!h) return out;
            using Describe_t = HRESULT(WINAPI*)(HANDLE, PWSTR*);
            using Query_t = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
            static const auto describe = reinterpret_cast<Describe_t>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));
            static const auto query = reinterpret_cast<Query_t>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
            const auto narrow = [](const wchar_t* w) {
                char b[260]{};
                WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof(b) - 1, nullptr, nullptr);
                return std::string(b);
            };
            if (PWSTR w = nullptr; describe && SUCCEEDED(describe(h, &w)) && w) {
                out = narrow(w);
                LocalFree(w);
            }
            void* start = nullptr;
            if (out.empty() && query && query(h, 9 /*ThreadQuerySetWin32StartAddress*/, &start, sizeof(start), nullptr) >= 0) {
                HMODULE m = nullptr;
                wchar_t path[MAX_PATH]{};
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       static_cast<LPCWSTR>(start), &m) && GetModuleFileNameW(m, path, MAX_PATH)) {
                    const wchar_t* file = wcsrchr(path, L'\\');
                    out = std::format("starts in {}+{:X}", narrow(file ? file + 1 : path), reinterpret_cast<std::uintptr_t>(start) - reinterpret_cast<std::uintptr_t>(m));
                }
            }
            CloseHandle(h);
            return out;
        }

        // How many times the screen has refreshed, by Windows' own count. The mode's number is not enough: with the monitor
        // asleep it stands still while vsync goes on at about 60 and the mode still says 144 (seen).
        std::uint64_t Refreshes() {
            using Timing_t = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
            static const auto timing = [] {
                const HMODULE m = LoadLibraryW(L"dwmapi.dll");
                return m ? reinterpret_cast<Timing_t>(GetProcAddress(m, "DwmGetCompositionTimingInfo")) : nullptr;
            }();
            DWM_TIMING_INFO t{};
            t.cbSize = sizeof(t);
            return timing && SUCCEEDED(timing(nullptr, &t)) ? t.cRefresh : 0;
        }

        json Screen() {
            struct Find { DWORD pid; HWND wnd; } f{GetCurrentProcessId(), nullptr};
            EnumWindows([](HWND w, LPARAM p) -> BOOL {
                auto& f = *reinterpret_cast<Find*>(p);
                DWORD pid = 0;
                wchar_t cls[64]{};
                GetWindowThreadProcessId(w, &pid);
                GetClassNameW(w, cls, 64);
                if (pid != f.pid || wcscmp(cls, L"Skyrim Special Edition") != 0) return TRUE;
                f.wnd = w;
                return FALSE;
            }, reinterpret_cast<LPARAM>(&f));
            json out = {{"inFront", f.wnd && GetForegroundWindow() == f.wnd}, {"minimized", f.wnd && IsIconic(f.wnd)}};
            RECT r{};
            if (f.wnd && GetClientRect(f.wnd, &r)) out["window"] = std::format("{}x{}", r.right, r.bottom);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (f.wnd && GetMonitorInfoW(MonitorFromWindow(f.wnd, MONITOR_DEFAULTTONEAREST), &mi) &&
                EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
                out["refreshHz"] = dm.dmDisplayFrequency;
            return out;
        }

        struct Run {
            Gpu gpu;
            Threads threads;
            Clock::time_point at;
            json scene;
            std::uint64_t refreshes = 0;
            bool noVsync = false;
        };
        std::mutex g_mx;
        std::optional<Run> g_run;

        double R(double v, int digits = 1) { const double p = std::pow(10.0, digits); return std::round(v * p) / p; }

        json Begin(double seconds, bool noVsync) {
            Run r;
            r.noVsync = noVsync;
            r.scene = Scene();
            const json s = HostService("frames_start", {{"seconds", seconds}, {"noVsync", noVsync}});
            if (s.contains("error")) return s;
            r.gpu = ReadGpu();
            r.threads = ReadThreads();
            r.refreshes = Refreshes();
            r.at = Clock::now();
            g_run = std::move(r);
            return {{"started", true}};
        }

        json End(bool detail) {
            const auto until = Clock::now();
            const std::uint64_t refreshes = Refreshes();
            const Gpu gpu = ReadGpu();
            const Threads threads = ReadThreads();
            json raw = HostService("frames_stop", json::object());
            const Run run = std::move(*g_run);
            g_run.reset();
            const double seconds = std::chrono::duration<double>(until - run.at).count();
            const double span = seconds * 1e7;   // 100 ns

            const auto total = raw["frameUs"].get<std::vector<std::uint32_t>>();
            const auto present = raw["presentUs"].get<std::vector<std::uint32_t>>();
            std::vector<bool> loading(total.size());
            for (const auto& i : raw["loadingFrames"]) loading[i.get<std::size_t>()] = true;

            json out = {{"seconds", R(seconds, 2)}};
            struct Slow { double at, ms, presentMs; };
            std::vector<double> ms;
            std::vector<Slow> all;
            double clock = 0, shown = 0, inPresent = 0;
            for (std::size_t i = 0; i < total.size(); ++i) {
                clock += total[i] / 1e6;
                if (loading[i]) continue;
                ms.push_back(total[i] / 1e3);
                shown += total[i] / 1e3;
                inPresent += present[i] / 1e3;
                all.push_back({clock, total[i] / 1e3, present[i] / 1e3});
            }
            if (ms.empty()) {
                out["error"] = total.empty() ? "no frame was shown: is the game minimized, or did another plugin replace the hook?"
                                             : "the whole sample was a loading screen";
                return out;
            }
            std::vector<double> sorted = ms;
            std::sort(sorted.begin(), sorted.end());
            const auto n = sorted.size();
            const double median = sorted[n / 2], fps = n * 1000.0 / shown;
            const auto low = [&](double share) {   // the mean of the slowest share of frames, as a frame rate
                const auto k = std::max<std::size_t>(1, static_cast<std::size_t>(std::llround(n * share)));
                return k * 1000.0 / std::accumulate(sorted.end() - static_cast<std::ptrdiff_t>(k), sorted.end(), 0.0);
            };
            out["frames"] = n;
            out["fps"] = R(fps);
            out["low1Fps"] = R(low(0.01));
            if (n >= 2000) out["low01Fps"] = R(low(0.001));
            out["frameMs"] = {{"median", R(median, 2)}, {"p5", R(sorted[n * 5 / 100], 2)}, {"p95", R(sorted[n * 95 / 100], 2)}, {"worst", R(sorted.back(), 1)}};
            if (n < 300) out["fewFrames"] = "under 300 frames: the 1% low rests on three frames or fewer";

            // Whole seconds, so two samples can be told apart from their own unrest.
            std::vector<double> perSecond;
            double t = 0;
            std::size_t c = 0;
            for (const double m : ms) {
                t += m; ++c;
                if (t >= 1000.0) { perSecond.push_back(c * 1000.0 / t); t = 0; c = 0; }
            }
            if (perSecond.size() >= 3) {
                const double mean = std::accumulate(perSecond.begin(), perSecond.end(), 0.0) / perSecond.size();
                double var = 0;
                for (const double v : perSecond) var += (v - mean) * (v - mean);
                const auto [lo, hi] = std::minmax_element(perSecond.begin(), perSecond.end());
                out["perSecond"] = {{"min", R(*lo)}, {"max", R(*hi)}, {"spread", R(std::sqrt(var / (perSecond.size() - 1)), 2)}};
                if (detail) { json a = json::array(); for (const double v : perSecond) a.push_back(R(v)); out["perSecond"]["fps"] = std::move(a); }
            }

            const double hitch = std::max(median * 2, median + 10);
            std::erase_if(all, [&](const Slow& s) { return s.ms < hitch; });
            const auto hitches = all.size();
            std::sort(all.begin(), all.end(), [](const Slow& a, const Slow& b) { return a.ms > b.ms; });
            if (all.size() > 8) all.resize(8);
            json slow = json::array();
            for (const auto& s : all) slow.push_back({{"atSecond", R(s.at, 2)}, {"ms", R(s.ms)}, {"inPresentMs", R(s.presentMs)}});
            out["hitches"] = {{"count", hitches}, {"overMs", R(hitch)}, {"slowest", std::move(slow)}};

            // --- the graphics card
            double gpuGame = -1, gpuAll = 0;
            std::uint64_t adapter = 0;
            for (const auto& [key, now] : gpu.nodes) {
                const auto was = run.gpu.nodes.find(key);
                if (!now.is3D || was == run.gpu.nodes.end()) continue;
                const double game = 100.0 * static_cast<double>(now.game - was->second.game) / span;
                if (game > gpuGame) { gpuGame = game; gpuAll = 100.0 * static_cast<double>(now.all - was->second.all) / span; adapter = key.first; }
            }
            if (gpuGame >= 0) {
                out["gpu"] = {{"gamePercent", R(gpuGame)}, {"otherProgramsPercent", R(std::max(0.0, gpuAll - gpuGame))}};
                if (const auto m = gpu.memory.find(adapter); m != gpu.memory.end())
                    out["gpu"]["memoryGB"] = {{"used", R(m->second.first / 1073741824.0, 2)}, {"budget", R(m->second.second / 1073741824.0, 2)}};
            }

            // --- the processor
            const DWORD shower = raw.value("presentThread", 0u);
            std::vector<std::pair<double, DWORD>> busy;
            double cores = 0;
            for (const auto& [id, now] : threads) {
                const auto was = run.threads.find(id);
                const double pct = 100.0 * static_cast<double>(now - (was == run.threads.end() ? 0 : was->second)) / span;
                cores += pct / 100.0;
                busy.emplace_back(pct, id);
            }
            std::sort(busy.rbegin(), busy.rend());
            json top = json::array();
            double main = 0;
            for (std::size_t i = 0; i < busy.size(); ++i) {
                if (busy[i].second == shower) main = busy[i].first;
                if (i >= (detail ? 12u : 4u) || busy[i].first < 1) continue;
                top.push_back({{"percentOfCore", R(busy[i].first)}, {"thread", busy[i].second == shower ? "main (shows the frames)" : ThreadName(busy[i].second)}});
            }
            const double busiest = busy.empty() ? 0 : busy.front().first;
            out["cpu"] = {{"mainThreadPercent", R(main)}, {"coresUsed", R(cores)}, {"busiest", std::move(top)}};
            out["presentMsPerFrame"] = R(inPresent / n, 2);

            PROCESS_MEMORY_COUNTERS_EX pm{};
            MEMORYSTATUSEX mem{sizeof(mem)};
            if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm)) && GlobalMemoryStatusEx(&mem))
                out["memoryGB"] = {{"game", R(pm.WorkingSetSize / 1073741824.0, 2)}, {"free", R(mem.ullAvailPhys / 1073741824.0, 2)}};

            // --- what holds it back
            json screen = Screen();
            const int sync = raw.value("syncInterval", 0);
            double hz = screen.value("refreshHz", 0u);
            bool asleep = false;
            if (run.refreshes && refreshes >= run.refreshes) {
                const double measured = static_cast<double>(refreshes - run.refreshes) / seconds;
                screen["measuredHz"] = R(measured);
                asleep = measured < 5;
                if (asleep) screen["note"] = "the monitor is asleep or off: Windows then holds vsync at about 60, whatever the mode says";
                hz = asleep ? 60 : measured;
            }
            screen["vsync"] = run.noVsync ? "off for this sample" : sync > 0 ? "on" : "off";
            const double cap = !run.noVsync && sync > 0 ? hz / sync : 0;
            const bool atRefresh = cap > 1 && fps > cap * 0.98 && fps < cap * 1.02;
            // A frame that takes the same time every time is being timed by something: work never repeats that exactly. The limiter
            // may sleep or spin, and a spinning one shows as a busy thread, so this is asked before the processor.
            const bool even = sorted[n * 95 / 100] - sorted[n * 5 / 100] < std::max(median * 0.03, 0.25);
            std::string limit, why;
            if (atRefresh && gpuGame < 93) {
                limit = "monitor";
                why = std::format("the frame rate is the {:.0f} Hz of the screen (vsync), so the real cost is hidden: measure with vsync=off", hz);
            } else if (gpuGame >= 93 || (gpuGame + (gpuAll - gpuGame) >= 97 && gpuGame > 60)) {
                limit = "graphics card";
                why = std::format("the card works {:.0f}% of the time for the game", gpuGame);
                if (gpuAll - gpuGame > 5) why += std::format(" and {:.0f}% for other programs", gpuAll - gpuGame);
            } else if (even) {
                limit = "frame limiter";
                why = std::format("nearly every frame takes the same {:.2f} ms, so something holds the rate at {:.1f}. {}", median, 1000.0 / median, inPresent / shown > 0.2
                    ? "The wait is where the picture is handed over: the driver, ENB or Windows"
                    : "The wait is inside the game's frame, as with Display Tweaks' limiter: a busy main thread is then the limiter itself");
            } else if (main >= 88) {
                limit = "processor, main thread";
                why = std::format("the game's main thread is busy {:.0f}% of the time while the card is at {:.0f}%", main, gpuGame);
            } else if (busiest >= 92) {
                limit = "processor, another thread";
                why = std::format("one thread is busy {:.0f}% of the time (see cpu.busiest) while the main thread waits part of it", busiest);
            } else if (gpuGame < 0) {
                limit = "unclear";
                why = "Windows gave no numbers for the graphics card";
            } else {
                limit = "unclear";
                why = std::format("neither is full (card {:.0f}%, main thread {:.0f}%): a frame limit, waiting on disk or another thread, or a mix that changes from moment to moment", gpuGame, main);
            }
            out["limitedBy"] = limit;
            out["why"] = why;
            out["screen"] = std::move(screen);

            if (const auto l = std::count(loading.begin(), loading.end(), true)) out["loadingFramesLeftOut"] = l;
            if (raw.value("skipped", 0ull) > 0) out["framesNotKept"] = raw["skipped"];
            json now = Scene();
            if (now != run.scene) out["sceneAtStart"] = run.scene;
            out["scene"] = std::move(now);
            return out;
        }
    }

    void Abandon() {
        std::lock_guard lk(g_mx);
        if (!g_run) return;
        g_run.reset();
        HostService("frames_stop", json::object());
    }

    json Measure(const json& params) {
        const std::string action = params.value("action", std::string("sample"));
        const double seconds = params.value("seconds", 10.0);
        const std::string vsync = params.value("vsync", std::string("keep"));
        if (vsync != "keep" && vsync != "off") return {{"error", "vsync must be keep or off"}};
        const bool noVsync = vsync == "off";
        std::unique_lock lk(g_mx, std::try_to_lock);
        if (!lk) return {{"error", "another measurement is running"}};
        if (action == "sample") {
            if (!(seconds >= 1 && seconds <= 60)) return {{"error", "seconds must be 1 to 60 (longer: action=start, then stop)"}};
            if (g_run) return {{"error", "a measurement was started and not stopped: action=stop first"}};
            if (json b = Begin(seconds, noVsync); b.contains("error")) return b;
            std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
            return End(params.value("detail", false));
        }
        if (action == "start") return Begin(params.value("limit", 900.0), noVsync);   // ends by itself after that long
        if (action == "stop") {
            if (!g_run) return {{"error", "nothing was started"}};
            return End(params.value("detail", false));
        }
        return {{"error", "action must be sample, start or stop"}};
    }
}
