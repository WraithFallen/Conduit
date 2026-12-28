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
#include "PerfMath.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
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
            struct Node { std::int64_t game = 0, all = -1; bool is3D = false; };   // all -1: Windows gave none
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

        using PerfMath::ThreadKey, PerfMath::Threads;
        struct Close { void operator()(void* h) const { CloseHandle(h); } };
        using Handle = std::unique_ptr<void, Close>;

        std::uint64_t Ticks(const FILETIME& f) { return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

        // Every thread seen stays open, so one that ends during the sample can still be asked how long it worked.
        class ThreadWatch {
            std::map<ThreadKey, Handle> m_open;

        public:
            Threads Read() {
                if (Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)); snap.get() != INVALID_HANDLE_VALUE) {
                    THREADENTRY32 te{sizeof(te)};
                    for (BOOL ok = Thread32First(snap.get(), &te); ok; ok = Thread32Next(snap.get(), &te)) {
                        if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
                        Handle h(OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID));
                        FILETIME c, x, k, u;
                        if (h && GetProcessIdOfThread(h.get()) == GetCurrentProcessId() && GetThreadTimes(h.get(), &c, &x, &k, &u)) m_open.try_emplace({te.th32ThreadID, Ticks(c)}, std::move(h));
                    }
                } else {
                    (void)snap.release();
                }
                Threads out;
                for (const auto& [key, h] : m_open) {
                    FILETIME c, x, k, u;
                    if (GetThreadTimes(h.get(), &c, &x, &k, &u)) out[key] = Ticks(k) + Ticks(u);
                }
                return out;
            }
        };

        std::uint64_t ProcessTime() {   // every thread there ever was, ended ones too
            FILETIME c, x, k, u;
            return GetProcessTimes(GetCurrentProcess(), &c, &x, &k, &u) ? Ticks(k) + Ticks(u) : 0;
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

        // Everything Windows counts, at one moment
        struct Counters {
            Gpu gpu;
            Threads threads;
            std::uint64_t process = 0, refreshes = 0, wall = 0;   // wall: the clock threads are born on
            Clock::time_point at;
        };

        // A sample is made of stretches without a loading screen: the frames of one are left out, so its counters must be as well.
        struct Run {
            ThreadWatch watch;
            Counters from;
            bool counting = false, ended = false;
            // the stretches added up
            double seconds = 0;
            struct Card { double game = 0, all = 0; bool allKnown = true; };
            std::map<NodeKey, Card> nodes;
            std::map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> memory;
            Threads threads;
            std::uint64_t process = 0, refreshes = 0;
            int unknownThreads = 0;
            bool refreshesKnown = true;

            json scene;
            bool noVsync = false;
            std::uint32_t loads = 0;
            std::jthread watcher;   // last: it stops before the rest goes

            Counters Read() {
                Counters c;
                FILETIME now;
                GetSystemTimeAsFileTime(&now);
                c.wall = Ticks(now);
                c.gpu = ReadGpu();
                c.threads = watch.Read();
                c.process = ProcessTime();
                c.refreshes = Refreshes();
                c.at = Clock::now();
                return c;
            }
            void Open() { from = Read(); counting = true; }
            void Shut() {
                if (!counting) return;
                counting = false;
                const Counters to = Read();
                seconds += std::chrono::duration<double>(to.at - from.at).count();
                for (const auto& [key, now] : to.gpu.nodes) {
                    const auto was = from.gpu.nodes.find(key);
                    if (!now.is3D || was == from.gpu.nodes.end() || now.game < was->second.game) continue;
                    auto& c = nodes[key];
                    c.game += static_cast<double>(now.game - was->second.game);
                    if (was->second.all >= 0 && now.all >= was->second.all) c.all += static_cast<double>(now.all - was->second.all);
                    else c.allKnown = false;
                }
                memory = to.gpu.memory;
                unknownThreads = std::max(unknownThreads, PerfMath::AddUse(threads, from.threads, to.threads, from.wall));
                process += to.process - from.process;
                if (from.refreshes && to.refreshes >= from.refreshes) refreshes += to.refreshes - from.refreshes; else refreshesKnown = false;
            }
            void Follow(const json& state) {   // from the watcher only
                const std::uint32_t now = state.value("changes", 0u);
                const bool loading = state.value("loading", false), on = state.value("on", false);
                if (counting && (loading || now != loads || !on)) Shut();
                loads = now;
                if (!on) ended = true;
                else if (!counting && !loading) Open();
            }
        };
        std::mutex g_mx;
        std::unique_ptr<Run> g_run;

        double R(double v, int digits = 1) { const double p = std::pow(10.0, digits); return std::round(v * p) / p; }

        json Begin(double seconds, bool noVsync) {
            if (g_run) {   // one that ran out may be forgotten, one that still counts may not
                if (HostService("frames_state", json::object()).value("on", false)) return {{"error", "a measurement was started and not stopped: action=stop first"}};
                g_run.reset();
            }
            auto r = std::make_unique<Run>();
            r->noVsync = noVsync;
            r->scene = Scene();
            const json s = HostService("frames_start", {{"seconds", seconds}, {"noVsync", noVsync}});
            if (s.contains("error")) return s;
            try {
                r->Follow(HostService("frames_state", json::object()));
                r->watcher = std::jthread([run = r.get()](std::stop_token stop) {
                    while (!stop.stop_requested() && !run->ended) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(25));
                        try { run->Follow(HostService("frames_state", json::object())); } catch (...) {}
                    }
                });
            } catch (...) {
                HostService("frames_stop", json::object());   // vsync must not stay off
                throw;
            }
            g_run = std::move(r);
            return {{"started", true}, {"seconds", seconds}};
        }

        json End(bool detail) {
            const auto held = std::move(g_run);
            Run& run = *held;
            run.watcher.request_stop();
            run.watcher.join();
            run.Shut();
            json raw = HostService("frames_stop", json::object());
            const double span = run.seconds * 1e7;   // 100 ns

            const auto total = raw["frameUs"].get<std::vector<std::uint32_t>>();
            const auto present = raw["presentUs"].get<std::vector<std::uint32_t>>();
            std::vector<bool> loading(total.size());
            for (const auto& i : raw["loadingFrames"]) loading[i.get<std::size_t>()] = true;

            json out = {{"seconds", R(run.seconds, 2)}};
            if (run.ended) out["endedByItself"] = "the time given at the start was up before the stop: this is that time only";
            struct Slow { double at, ms, presentMs; };
            std::vector<double> ms, perSecond;   // whole seconds, so two samples can be told apart from their own unrest
            double t = 0;
            std::size_t c = 0;
            std::vector<Slow> all;
            double clock = 0, shown = 0, inPresent = 0;
            for (std::size_t i = 0; i < total.size(); ++i) {
                clock += total[i] / 1e6;
                if (loading[i]) { t = 0; c = 0; continue; }   // a second never spans a loading screen
                ms.push_back(total[i] / 1e3);
                shown += total[i] / 1e3;
                t += total[i] / 1e3;
                ++c;
                if (t >= 1000.0) { perSecond.push_back(c * 1000.0 / t); t = 0; c = 0; }
                inPresent += present[i] / 1e3;
                all.push_back({clock, total[i] / 1e3, present[i] / 1e3});
            }
            const auto failed = raw.value("failed", 0ull), occluded = raw.value("occluded", 0ull);
            if (ms.empty() || shown <= 0) {
                out["error"] = failed ? std::format("no frame was shown: the graphics card refused {}", failed)
                             : total.empty() ? "no frame was shown: is the game minimized, or did another plugin replace the hook?"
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
            double gpuGame = -1, gpuAll = -1;
            std::uint64_t adapter = 0;
            if (span > 0)
                for (const auto& [key, x] : run.nodes)
                    if (const double game = 100.0 * x.game / span; game > gpuGame) { gpuGame = game; gpuAll = x.allKnown ? 100.0 * x.all / span : -1; adapter = key.first; }
            if (gpuGame >= 0) {
                out["gpu"] = {{"gamePercent", R(gpuGame)}, {"otherProgramsPercent", gpuAll < 0 ? json(nullptr) : json(R(std::max(0.0, gpuAll - gpuGame)))}};
                if (const auto m = run.memory.find(adapter); m != run.memory.end())
                    out["gpu"]["memoryGB"] = {{"used", R(m->second.first / 1073741824.0, 2)}, {"budget", R(m->second.second / 1073741824.0, 2)}};
            }

            // --- the processor
            const DWORD shower = raw.value("presentThread", 0u);
            std::vector<std::pair<double, DWORD>> busy;
            double listed = 0;
            for (const auto& [key, used] : run.threads) {
                const double pct = span > 0 ? 100.0 * static_cast<double>(used) / span : 0;
                listed += pct / 100.0;
                busy.emplace_back(pct, key.first);
            }
            const double cores = span > 0 ? static_cast<double>(run.process) / span : 0;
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
            if (cores - listed > 0.05) out["cpu"]["shortLivedThreadsCores"] = R(cores - listed, 2);   // came and went between two readings
            if (run.unknownThreads) out["cpu"]["threadsNotCounted"] = run.unknownThreads;
            out["presentMsPerFrame"] = R(inPresent / n, 2);

            PROCESS_MEMORY_COUNTERS_EX pm{};
            MEMORYSTATUSEX mem{sizeof(mem)};
            if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm)) && GlobalMemoryStatusEx(&mem))
                out["memoryGB"] = {{"game", R(pm.WorkingSetSize / 1073741824.0, 2)}, {"free", R(mem.ullAvailPhys / 1073741824.0, 2)}};

            // --- what holds it back
            json screen = Screen();
            const int sync = raw.value("syncInterval", 0);
            double hz = screen.value("refreshHz", 0u);
            PerfMath::In in;
            if (run.refreshesKnown && run.seconds > 0) {
                const double measured = static_cast<double>(run.refreshes) / run.seconds;
                screen["measuredHz"] = R(measured);
                in.asleep = measured < 5;
                if (in.asleep) screen["note"] = "the screen hardly refreshed: it is probably asleep or off, and Windows then holds vsync at about 60, whatever the mode says";
                hz = in.asleep ? 60 : measured;
            }
            screen["vsync"] = run.noVsync ? "off for this sample" : sync > 0 ? "on" : "off";
            in.frames = n;
            in.fps = fps;
            in.median = median;
            in.p5 = sorted[n * 5 / 100];
            in.p95 = sorted[n * 95 / 100];
            in.presentShare = inPresent / shown;
            in.gpuGame = gpuGame;
            in.gpuAll = gpuAll;
            in.main = main;
            in.busiest = busiest;
            in.hz = hz;
            in.sync = run.noVsync ? 0 : sync;
            in.syncChanged = !run.noVsync && raw.value("syncIntervalChanges", 0) > 0;
            const double apart = std::fabs(run.seconds - shown / 1000);   // counters against frames: a hitch at the end, loads shorter than the watcher's step
            in.incomplete = raw.value("skipped", 0ull) > 0 || apart > std::max(0.25, run.seconds * 0.05);
            if (apart > 0.1) out["framesCoverSeconds"] = R(shown / 1000, 2);
            const auto verdict = PerfMath::Judge(in);
            out["limitedBy"] = verdict.limitedBy;
            if (!verdict.likely.empty()) out["likely"] = verdict.likely;
            out["why"] = verdict.why;
            if (failed) out["framesRefused"] = failed;
            if (occluded) out["framesWhileCovered"] = occluded;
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
        g_run.reset();   // its watcher first
        HostService("frames_stop", json::object());
    }

    json Measure(const json& params) {
        const std::string action = params.value("action", std::string("sample"));
        const double seconds = params.value("seconds", action == "start" ? 900.0 : 10.0);
        const bool detail = params.value("detail", false);   // read before anything starts: a wrong type must not leave vsync off
        const std::string vsync = params.value("vsync", std::string("keep"));
        if (vsync != "keep" && vsync != "off") return {{"error", "vsync must be keep or off"}};
        const bool noVsync = vsync == "off";
        std::unique_lock lk(g_mx, std::try_to_lock);
        if (!lk) return {{"error", "another measurement is running"}};
        if (action == "sample") {
            if (!(seconds >= 1 && seconds <= 60)) return {{"error", "seconds must be 1 to 60 (longer: action=start, then stop)"}};
            if (json b = Begin(seconds + 10, noVsync); b.contains("error")) return b;
            std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
            return End(detail);
        }
        if (action == "start") {   // ends by itself after that long
            if (!(seconds >= 1 && seconds <= 900)) return {{"error", "seconds must be 1 to 900"}};
            return Begin(seconds, noVsync);
        }
        if (action == "stop") {
            if (!g_run) return {{"error", "nothing was started"}};
            return End(detail);
        }
        return {{"error", "action must be sample, start or stop"}};
    }
}
