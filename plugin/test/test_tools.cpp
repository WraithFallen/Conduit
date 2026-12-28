// Offline: the wrong answers (measure_performance) and 852 (check_path) found, plus random checks against brute force.
//   test\run_tests.cmd
#include "PerfMath.h"
#include "TriGap.h"
#include <chrono>
#include <cstdio>
#include <random>
using namespace Conduit;

static int g_bad = 0, g_all = 0;
static void Check(bool ok, const char* what) { ++g_all; if (!ok) { ++g_bad; std::printf("  FAIL %s\n", what); } }
static void Is(const PerfMath::In& i, const char* by, const char* likely, const char* what) {
    const auto v = PerfMath::Judge(i);
    ++g_all;
    if (v.limitedBy != by || v.likely != likely) { ++g_bad; std::printf("  FAIL %s: %s / %s (%s)\n", what, v.limitedBy.c_str(), v.likely.c_str(), v.why.c_str()); }
}

static void Verdicts() {
    PerfMath::In v;   // 60 Hz, vsync on, 60 fps
    v.frames = 600; v.fps = 60; v.median = 16.667; v.p5 = 16.4; v.p95 = 16.9; v.hz = 60; v.sync = 1; v.gpuGame = 40; v.gpuAll = 41; v.main = 50; v.busiest = 50;
    Is(v, "monitor", "", "vsync, nothing full");
    for (const double g : {93.0, 99.0}) { auto x = v; x.gpuGame = x.gpuAll = g; Is(x, "unclear", "monitor", "at the refresh rate with a full card"); }
    { auto x = v; x.gpuGame = x.gpuAll = 92.99; Is(x, "monitor", "", "at the refresh rate, card at 92.99"); }
    { auto x = v; x.gpuGame = x.gpuAll = -1; Is(x, "unclear", "monitor", "vsync without card numbers"); }
    { auto x = v; x.syncChanged = true; Is(x, "unclear", "", "vsync switched"); }
    { auto x = v; x.fps = 55; x.p95 = 33.3; Is(x, "monitor", "", "vsync with missed refreshes"); }
    { auto x = v; x.asleep = true; Is(x, "monitor", "", "screen asleep, held at 60"); }
    PerfMath::In p;   // no vsync, held at 100
    p.frames = 1000; p.fps = 100; p.median = 10; p.p5 = 9.95; p.p95 = 10.05; p.gpuGame = p.gpuAll = 94; p.main = 50; p.busiest = 50; p.hz = 144;
    Is(p, "unclear", "graphics card", "even frames with a full card");
    { auto x = p; x.gpuGame = 70; x.gpuAll = 97; Is(x, "unclear", "graphics card", "even frames, card full with other programs"); }
    { auto x = p; x.gpuGame = x.gpuAll = 40; x.p5 = 9.8; x.p95 = 10.2; x.main = x.busiest = 90; Is(x, "unclear", "processor, main thread", "a limiter that spins"); }
    { auto x = p; x.gpuGame = x.gpuAll = 40; x.main = x.busiest = 99; Is(x, "unclear", "processor, main thread", "very regular processor work"); }
    { auto x = p; x.gpuGame = x.gpuAll = 40; Is(x, "unclear", "frame limiter", "even frames, nothing full"); }
    { auto x = p; x.gpuGame = x.gpuAll = 40; x.fps = 200; x.median = 5; x.p5 = 4.9; x.p95 = 5.1; Is(x, "unclear", "", "4 percent spread at 5 ms is not a limiter"); }
    { auto x = p; x.gpuGame = x.gpuAll = 40; x.frames = 1; x.p5 = x.p95 = 10; Is(x, "unclear", "", "one frame proves nothing"); }
    { auto x = p; x.gpuGame = x.gpuAll = -1; x.p5 = 7; x.p95 = 14; x.main = x.busiest = 95; Is(x, "unclear", "processor, main thread", "no card numbers"); }
    PerfMath::In r = p;   // real work: uneven
    r.p5 = 8; r.p95 = 14;
    Is(r, "graphics card", "", "uneven, full card");
    { auto x = r; x.gpuGame = x.gpuAll = 60; x.main = x.busiest = 95; Is(x, "processor, main thread", "", "uneven, full main thread"); }
    { auto x = r; x.gpuGame = x.gpuAll = 60; x.busiest = 95; Is(x, "unclear", "processor, another thread", "uneven, another thread full"); }
    { auto x = r; x.gpuGame = x.gpuAll = 96; x.main = x.busiest = 96; Is(x, "unclear", "graphics card and main thread, both full", "both full"); }
    { auto x = v; x.fps = 40; x.p95 = 33.3; Check(PerfMath::Judge(x).why.find("40 a second") != std::string::npos, "a 40 fps sample is not told as 60"); }
    { auto x = p; x.gpuGame = x.gpuAll = -1; Check(PerfMath::Judge(x).why.find("nothing is full") == std::string::npos, "no card numbers: not 'nothing is full'"); }
    { auto x = r; x.gpuGame = 70; x.gpuAll = -1; Is(x, "unclear", "", "total unknown is not full"); }
    { auto x = r; x.incomplete = true; Is(x, "unclear", "graphics card", "frames not kept"); }
}

static void Frames() {
    using namespace std::chrono_literals;
    using C = PerfMath::FrameLog::Clock;
    const C::time_point t0{1h};
    PerfMath::FrameLog l;
    l.Reset(10);
    const auto show = [&](std::chrono::milliseconds at, std::int32_t hr = 0, std::uint32_t sync = 1, bool loading = false, std::uint32_t loads = 0) { l.Add(t0 + at - 1ms, t0 + at, hr, sync, loading, loads); };
    show(0ms); show(10ms, static_cast<std::int32_t>(0x887A000A)); show(20ms);
    Check(l.frames.size() == 1 && l.frames[0].totalUs == 20000 && l.failed == 1, "a refused frame is no frame");
    show(30ms, 0x087A0001);
    Check(l.frames.size() == 2 && l.occluded == 1, "a covered window still counts, and is told");
    show(40ms, 0, 1, false, 2); show(50ms, 0, 1, true, 3); show(60ms, 0, 1, false, 4); show(70ms, 0, 1, false, 4);
    Check(l.frames[2].loading && l.frames[3].loading && l.frames[4].loading && !l.frames[5].loading, "loads: within a frame, during, closing, after");
    show(80ms, 0, 0, false, 4);
    Check(l.intervalChanges == 1, "vsync switched");
    show(80ms + 5000s, 0, 0, false, 4);
    Check(l.frames.back().totalUs == 0xFFFFFFFF, "a very long gap does not wrap");
    for (int i = 0; i < 5; ++i) show(5100s + i * 10ms, 0, 0, false, 4);
    Check(l.frames.size() == 10 && l.skipped == 3, "no room left is told");
}

static void ThreadUse() {
    PerfMath::Threads sum;
    // 7 ended and its number went to a new thread; 8 was there but the first reading missed it; 9 ended in between (its handle still answers)
    const PerfMath::Threads was = {{{7, 100}, 1000000}, {{9, 100}, 50}}, now = {{{7, 100}, 1000500}, {{7, 600}, 100000}, {{8, 200}, 777777}, {{9, 100}, 80050}};
    Check(PerfMath::AddUse(sum, was, now, 500) == 1, "a missed older thread is not counted");
    Check(sum[{7, 100}] == 500 && sum[{7, 600}] == 100000 && !sum.contains({8, 200}) && sum[{9, 100}] == 80000, "reused number, new thread, ended thread");
    Check(PerfMath::AddUse(sum, {{{1, 1}, 10}}, {{{1, 1}, 5}}, 500) == 1 && !sum.contains({1, 1}), "a count that went back is dropped");
}

static void Gaps() {
    using namespace TriGap;
    const auto gap = [](std::vector<Tri> a, std::vector<Tri> b) { return std::sqrt(Nearest(a, b).d2); };
    const Tri A{{{0, 0, 0}, {100, 0, 0}, {0, 100, 0}}};
    Check(gap({A}, {{{{101, 0, 0}, {111, 0, 0}, {101, 10, 0}}}}) == 1, "gap 1 was told as 51");
    Check(gap({A}, {{{{101, 0, 0}, {1201, 0, 0}, {1201, 10, 0}}}}) == 1, "gap 1 was told as never within 512");
    Check(gap({A}, {{{{900, 0, 0}, {910, 0, 0}, {900, 10, 0}}}}) == 800, "gap 800");
    Check(gap({A}, {{{{0, 100, 0}, {100, 0, 0}, {100, 100, 0}}}}) == 0, "they touch");
    Check(gap({A}, {{{{10, 10, 64}, {20, 10, 64}, {10, 20, 64}}}}) == 64, "one above the middle of the other");
    Check(gap({A}, {{{{20, 20, -5}, {20, 20, 5}, {25, 25, 5}}}}) == 0, "one goes through the other");
    Check(gap({{{{0, 0, 0}, {0, 0, 0}, {2, 0, 0}}}}, {{{{1, 5, 0}, {1, 9, 0}, {2, 9, 0}}}}) == 5, "a triangle without area");
    Check(Nearest({}, {A}).d2 == std::numeric_limits<double>::max(), "nothing to compare");

    for (const double o : {0.0, 200000.0}) {   // two long edges in one plane that cross at a very small angle
        const V k{o, o, o};
        const auto at = [&](double x, double y) { return k + V{x, y, 0}; };
        Check(gap({{{at(-512, 0), at(512, 0), at(-512, 0)}}}, {{{at(-512, -.25), at(512, .25), at(-512, -.25)}}}) < 1e-6, "flat crossing");
        Check(gap({{{at(-512, 0), at(512, 0), at(-512, -.0625)}}}, {{{at(-512, -.25), at(512, .25), at(512, .3125)}}}) < 1e-6, "crossing with area");
        Check(std::fabs(gap({{{at(0, 0), at(0, 0), at(0, 0)}}}, {{{at(-1, -1), at(1, 1.015625), at(-1, -1)}}}) - .00550273) < 1e-6, "a point beside an edge");
        Check(std::fabs(gap({{{at(0, 0), at(100, 0), at(0, 100)}}}, {{{at(0, 0) + V{0, 0, .5}, at(100, 0) + V{0, 0, .5}, at(0, 100) + V{0, 0, .5}}}}) - .5) < 1e-9, "half a unit above");
    }

    // against every pair, at world coordinates; and against points spread over both triangles, which can only be farther
    std::mt19937 rnd(1);
    std::uniform_real_distribution<double> at(0, 3000), size(-150, 150), u(0, 1);
    const auto cloud = [&](int n, V o) {
        std::vector<Tri> t(n);
        for (auto& x : t) { const V c = o + V{at(rnd), at(rnd), at(rnd) / 20}; for (auto& p : x.p) p = c + V{size(rnd), size(rnd), size(rnd) / 5}; }
        return t;
    };
    for (int round = 0; round < 60; ++round) {
        const auto a = cloud(60, {-90000, 70000, 0}), b = cloud(60, {-90000 + 3200.0 * (round % 3), 70000, 0});
        double brute = std::numeric_limits<double>::max(), points = brute;
        for (const auto& x : a) for (const auto& y : b) {
            brute = std::min(brute, Triangles(x, y).d2);
            for (int i = 0; i < 4; ++i) {
                const auto on = [&](const Tri& t) { double s = u(rnd), r = u(rnd); if (s + r > 1) s = 1 - s, r = 1 - r; return t.p[0] + (t.p[1] - t.p[0]) * s + (t.p[2] - t.p[0]) * r; };
                points = std::min(points, Dist2(on(x), on(y)));
            }
        }
        Check(Nearest(a, b).d2 == brute, "tree against every pair");
        Check(std::sqrt(points) >= std::sqrt(brute) - 1e-6, "no two points are nearer");
    }
    for (const double apart : {0.0, 20000.0}) {
        const auto a = cloud(60000, {}), b = cloud(20000, {3300 + apart, 0, 0});
        const auto t = std::chrono::steady_clock::now();
        const auto d = Nearest(a, b);
        std::printf("  60,000 against 20,000 triangles: %.0f ms (gap %.1f)\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(), std::sqrt(d.d2));
    }

    // A -> X, B -> Y, nothing back: Y does not lead to B
    const int next[4] = {2, 3, -1, -1};   // A 0, B 1, X 2, Y 3
    const auto in = CanReach(1, 4, 1, [&](std::uint32_t t, int) { return static_cast<std::int64_t>(next[t]); });
    Check(!in[0] && in[1] && !in[2] && !in[3], "only what leads to the goal");
    const auto to = CanReach(3, 4, 1, [&](std::uint32_t t, int) { return static_cast<std::int64_t>(next[t]); });
    Check(!to[0] && to[1] && !to[2] && to[3], "backwards over a one-way link");
}

int main() {
    Verdicts(); Frames(); ThreadUse(); Gaps();
    std::printf("%d checks, %d wrong\n", g_all, g_bad);
    return g_bad != 0;
}
