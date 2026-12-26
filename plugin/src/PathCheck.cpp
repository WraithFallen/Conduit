#include "PathCheck.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <queue>
#include <set>
#include <unordered_map>
#include <vector>

// Its own search over the loaded navmeshes (triangles, their neighbours, and the links between meshes), so it can also say WHERE
// a route breaks, which the game's path finder does not. Read-only, game thread. It knows the ground, not the crowd: people,
// closed doors, moved furniture and scripts are not seen.
namespace Conduit::PathCheck {
    namespace {
        using Vec3 = RE::NiPoint3;
        constexpr std::uint16_t kNone = 0xFFFF;
        constexpr std::uint32_t kNowhere = 0xFFFFFFFF;

        double R(float v) { return std::round(static_cast<double>(v)); }
        json Pos(const Vec3& p) { return { R(p.x), R(p.y), R(p.z) }; }

        struct Mesh { RE::NavMesh* nav; std::uint32_t first; };

        struct Ground {
            std::vector<Mesh> meshes;
            std::unordered_map<RE::FormID, std::uint32_t> byId;   // navmesh -> index in meshes
            std::vector<std::uint32_t> owner;                     // triangle -> mesh
            std::size_t linksOut = 0;                             // links into meshes that are not loaded

            void Add(RE::TESObjectCELL* cell) {
                if (!cell || !Helpers::FormReadable(cell)) return;
                auto* list = cell->GetRuntimeData().navMeshes;
                if (!list) return;
                for (auto& p : list->navMeshes) {
                    auto* nav = p.get();
                    if (!nav || !Helpers::FormReadable(nav) || nav->triangles.empty() || !byId.emplace(nav->GetFormID(), static_cast<std::uint32_t>(meshes.size())).second) continue;
                    meshes.push_back({nav, static_cast<std::uint32_t>(owner.size())});
                    owner.insert(owner.end(), nav->triangles.size(), static_cast<std::uint32_t>(meshes.size() - 1));
                }
            }

            const RE::BSNavmeshTriangle& Tri(std::uint32_t t) const { const auto& m = meshes[owner[t]]; return m.nav->triangles[t - m.first]; }
            Vec3 Corner(std::uint32_t t, int i) const {
                const auto& v = meshes[owner[t]].nav->vertices;
                const auto n = Tri(t).vertices[i];
                return n < v.size() ? v[n].location : Vec3{};
            }
            Vec3 Center(std::uint32_t t) const { return (Corner(t, 0) + Corner(t, 1) + Corner(t, 2)) / 3.0f; }
            bool Usable(std::uint32_t t, bool large) const {
                using F = RE::BSNavmeshTriangle::TriangleFlag;
                const auto f = Tri(t).triangleFlags;
                return !f.any(F::kDeleted) && !(large && f.any(F::kNoLargeCreatures));
            }

            struct Step { std::uint32_t to = kNowhere; RE::EDGE_EXTRA_INFO_TYPE kind = RE::EDGE_EXTRA_INFO_TYPE::kInvalid; bool unloaded = false; };
            Step Across(std::uint32_t t, int edge) const {
                Step s;
                const auto& m = meshes[owner[t]];
                const auto& tri = Tri(t);
                const auto n = tri.triangles[edge];
                if (n == kNone) return s;
                if ((tri.triangleFlags.underlying() >> edge & 1) == 0) {
                    if (n < m.nav->triangles.size()) s.to = m.first + n;
                    return s;
                }
                if (n >= m.nav->extraEdgeInfo.size()) return s;
                const auto& x = m.nav->extraEdgeInfo[n];
                s.kind = x.type.get();
                const auto it = byId.find(x.portal.otherMeshID);
                if (it == byId.end()) { s.unloaded = true; return s; }
                const auto& other = meshes[it->second];
                if (x.portal.triangle < other.nav->triangles.size()) s.to = other.first + x.portal.triangle;
                return s;
            }
        };

        // The nearest point of a triangle to p
        Vec3 Nearest(const Vec3& p, const Vec3& a, const Vec3& b, const Vec3& c) {
            const Vec3 ab = b - a, ac = c - a, ap = p - a;
            const float d1 = ab.Dot(ap), d2 = ac.Dot(ap);
            if (d1 <= 0 && d2 <= 0) return a;
            const Vec3 bp = p - b;
            const float d3 = ab.Dot(bp), d4 = ac.Dot(bp);
            if (d3 >= 0 && d4 <= d3) return b;
            const float vc = d1 * d4 - d3 * d2;
            if (vc <= 0 && d1 >= 0 && d3 <= 0) return a + ab * (d1 / (d1 - d3));
            const Vec3 cp = p - c;
            const float d5 = ab.Dot(cp), d6 = ac.Dot(cp);
            if (d6 >= 0 && d5 <= d6) return c;
            const float vb = d5 * d2 - d1 * d6;
            if (vb <= 0 && d2 >= 0 && d6 <= 0) return a + ac * (d2 / (d2 - d6));
            const float va = d3 * d6 - d5 * d4;
            if (va <= 0 && d4 - d3 >= 0 && d5 - d6 >= 0) return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
            const float sum = va + vb + vc;
            return sum == 0 ? a : a + ab * (vb / sum) + ac * (vc / sum);
        }

        struct Spot { std::uint32_t tri = kNowhere; Vec3 at; float off = std::numeric_limits<float>::max(); };

        Spot Find(const Ground& g, const Vec3& p, bool large) {
            Spot best;
            for (std::uint32_t t = 0; t < g.owner.size(); ++t) {
                if (!g.Usable(t, large)) continue;
                const Vec3 q = Nearest(p, g.Corner(t, 0), g.Corner(t, 1), g.Corner(t, 2));
                const float d = q.GetDistance(p);
                if (d < best.off) best = {t, q, d};
            }
            return best;
        }

        std::vector<std::uint8_t> Reach(const Ground& g, std::uint32_t start, bool large, bool drops) {
            std::vector<std::uint8_t> in(g.owner.size());
            std::vector<std::uint32_t> todo{start};
            in[start] = 1;
            while (!todo.empty()) {
                const auto t = todo.back();
                todo.pop_back();
                for (int e = 0; e < 3; ++e) {
                    const auto s = g.Across(t, e);
                    if (s.to == kNowhere || in[s.to] || !g.Usable(s.to, large)) continue;
                    if (!drops && (s.kind == RE::EDGE_EXTRA_INFO_TYPE::kLedgeUp || s.kind == RE::EDGE_EXTRA_INFO_TYPE::kLedgeDown)) continue;
                    in[s.to] = 1;
                    todo.push_back(s.to);
                }
            }
            return in;
        }

        json MeshName(const Ground& g, std::uint32_t t) {
            auto* nav = g.meshes[g.owner[t]].nav;
            const auto* file = nav->GetFile(-1);
            const auto* from = nav->GetFile(0);
            json j = {{"navmesh", std::format("{:08X}", nav->GetFormID())}, {"triangle", t - g.meshes[g.owner[t]].first}};
            if (file) j["lastEditedBy"] = std::string(file->GetFilename());
            if (from && from != file) j["from"] = std::string(from->GetFilename());
            return j;
        }

        bool Point(const json& params, const char* key, Vec3& out, json& said, std::string& error) {
            const std::string v = params.value(key, std::string());
            if (v.empty() || v == "player") {
                out = RE::PlayerCharacter::GetSingleton()->GetPosition();
                said = "player";
                return true;
            }
            if (v.find(',') != std::string::npos) {
                float f[3]{};
                if (sscanf_s(v.c_str(), " %f , %f , %f", &f[0], &f[1], &f[2]) != 3 || !std::isfinite(f[0] + f[1] + f[2])) { error = std::format("{}: a point is x,y,z", key); return false; }
                out = {f[0], f[1], f[2]};
                said = v;
                return true;
            }
            RE::TESObjectREFR* ref = nullptr;
            try { if (auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(v))) ref = form->As<RE::TESObjectREFR>(); } catch (...) {}
            if (!ref) { error = std::format("{}: no placed object with this refId: {}", key, v); return false; }
            out = ref->GetPosition();
            said = std::format("{} {:08X}", Helpers::GetRefName(ref), ref->GetFormID());
            return true;
        }
    }

    json Check(const json& params) {
        auto* tes = RE::TES::GetSingleton();
        if (!tes || !RE::PlayerCharacter::GetSingleton()->GetParentCell()) return {{"error", "no place is loaded"}};
        Vec3 a, b;
        json saidA, saidB;
        std::string error;
        if (!Point(params, "from", a, saidA, error) || !Point(params, "to", b, saidB, error)) return {{"error", error}};
        const bool large = params.value("large", false), drops = params.value("drops", true);

        Ground g;
        std::vector<RE::TESObjectCELL*> cells;
        if (tes->interiorCell) cells.push_back(tes->interiorCell);
        else if (auto* grid = tes->gridCells)
            for (std::uint32_t x = 0; x < grid->length; ++x)
                for (std::uint32_t y = 0; y < grid->length; ++y)
                    if (auto* c = grid->GetCell(x, y)) cells.push_back(c);
        for (auto* c : cells) g.Add(c);
        if (g.owner.empty()) return {{"error", "no navmesh is loaded here: nobody can walk in this place by themselves"}};

        const Spot from = Find(g, a, large), to = Find(g, b, large);
        json out = {{"from", {{"what", saidA}, {"pos", Pos(a)}, {"offNavmesh", R(from.off)}}}, {"to", {{"what", saidB}, {"pos", Pos(b)}, {"offNavmesh", R(to.off)}}},
                    {"loaded", {{"navmeshes", g.meshes.size()}, {"triangles", g.owner.size()}}}};
        if (from.tri == kNowhere || to.tri == kNowhere) return {{"error", "no usable triangle here"}};
        out["from"].update(MeshName(g, from.tri));
        out["to"].update(MeshName(g, to.tri));
        constexpr float kFar = 128;   // a person standing this far from any navmesh is not on it
        json notes = json::array();
        for (const auto& [s, n] : {std::pair{&from, "from"}, std::pair{&to, "to"}})
            if (s->off > kFar) notes.push_back(std::format("{} is {:.0f} units from the nearest navmesh: the answer is about the nearest walkable spot", n, s->off));

        // Dijkstra with the straight line as its guide, from spot to spot
        struct Best { float cost = std::numeric_limits<float>::max(); std::uint32_t prev = kNowhere; Vec3 at; RE::EDGE_EXTRA_INFO_TYPE kind = RE::EDGE_EXTRA_INFO_TYPE::kInvalid; bool shut = false; };
        std::vector<Best> best(g.owner.size());
        using Q = std::pair<float, std::uint32_t>;
        std::priority_queue<Q, std::vector<Q>, std::greater<>> open;
        best[from.tri].cost = 0;
        best[from.tri].at = from.at;
        open.emplace(from.at.GetDistance(to.at), from.tri);
        bool leaves = false;
        while (!open.empty()) {
            const auto t = open.top().second;
            open.pop();
            if (best[t].shut) continue;
            best[t].shut = true;
            if (t == to.tri) break;
            for (int e = 0; e < 3; ++e) {
                const auto s = g.Across(t, e);
                if (s.unloaded) leaves = true;
                if (s.to == kNowhere || best[s.to].shut || !g.Usable(s.to, large)) continue;
                const bool ledge = s.kind == RE::EDGE_EXTRA_INFO_TYPE::kLedgeUp || s.kind == RE::EDGE_EXTRA_INFO_TYPE::kLedgeDown;
                if (ledge && !drops) continue;
                const Vec3 mid = ledge ? g.Center(s.to) : (g.Corner(t, e) + g.Corner(t, (e + 1) % 3)) / 2.0f;
                const float cost = best[t].cost + best[t].at.GetDistance(mid);
                if (cost >= best[s.to].cost) continue;
                best[s.to] = {cost, t, mid, s.kind, false};
                open.emplace(cost + mid.GetDistance(to.at), s.to);
            }
        }

        const bool ok = best[to.tri].shut;
        out["canWalk"] = ok;
        if (ok) {
            std::vector<std::uint32_t> way;
            for (auto t = to.tri; t != kNowhere; t = best[t].prev) way.push_back(t);
            std::reverse(way.begin(), way.end());
            std::vector<Vec3> line;
            for (const auto t : way) line.push_back(best[t].at);
            line.push_back(to.at);
            out["distance"] = R(best[to.tri].cost + best[to.tri].at.GetDistance(to.at));
            out["straightLine"] = R(from.at.GetDistance(to.at));
            json ledges = json::array(), switches = json::array(), seams = json::array();
            for (std::size_t i = 1; i < way.size(); ++i) {
                const auto k = best[way[i]].kind;
                if (k == RE::EDGE_EXTRA_INFO_TYPE::kLedgeUp || k == RE::EDGE_EXTRA_INFO_TYPE::kLedgeDown)
                    ledges.push_back({{"pos", Pos(best[way[i]].at)}, {"kind", k == RE::EDGE_EXTRA_INFO_TYPE::kLedgeUp ? "jump up" : "drop"}});
                if (k == RE::EDGE_EXTRA_INFO_TYPE::kEnableDisablePortal) switches.push_back(Pos(best[way[i]].at));
                if (g.owner[way[i]] != g.owner[way[i - 1]] && seams.size() < 12) seams.push_back({{"pos", Pos(best[way[i]].at)}, {"into", MeshName(g, way[i])}});
            }
            if (!ledges.empty()) out["jumps"] = std::move(ledges);
            if (!switches.empty()) out["switchedLinks"] = std::move(switches);
            out["seams"] = std::move(seams);
            json points = json::array();
            const std::size_t step = std::max<std::size_t>(1, line.size() / 10);
            for (std::size_t i = 0; i < line.size(); i += step) points.push_back(Pos(line[i]));
            points.push_back(Pos(line.back()));
            out["points"] = std::move(points);
            // doors that stand on the way: the navmesh runs through them, a locked one still stops people without the key
            json doors = json::array();
            for (auto* c : cells)
                c->ForEachReference([&](RE::TESObjectREFR* ref) {
                    constexpr auto kNext = RE::BSContainer::ForEachResult::kContinue;
                    if (!ref || !Helpers::FormReadable(ref) || ref->IsDisabled() || doors.size() >= 10) return kNext;
                    auto* base = ref->GetBaseObject();
                    if (!base || base->GetFormType() != RE::FormType::Door || ref->extraList.HasType(RE::ExtraDataType::kTeleport)) return kNext;
                    const Vec3 p = ref->GetPosition();
                    for (std::size_t i = 1; i < line.size(); ++i) {
                        const Vec3 d = line[i] - line[i - 1];
                        const float len = d.Dot(d), f = len > 0 ? std::clamp((p - line[i - 1]).Dot(d) / len, 0.0f, 1.0f) : 0;
                        const Vec3 q = line[i - 1] + d * f;
                        if (std::hypot(q.x - p.x, q.y - p.y) < 80 && std::fabs(q.z - p.z) < 100) {
                            doors.push_back({{"refId", std::format("{:08X}", ref->GetFormID())}, {"name", Helpers::GetRefName(ref)}, {"locked", ref->IsLocked()}});
                            break;
                        }
                    }
                    return kNext;
                });
            if (!doors.empty()) out["doorsOnTheWay"] = std::move(doors);
        } else {
            const auto mine = Reach(g, from.tri, large, drops), theirs = Reach(g, to.tri, large, drops);
            const auto size = [](const std::vector<std::uint8_t>& v) { return std::count(v.begin(), v.end(), std::uint8_t{1}); };
            out["reachableTriangles"] = {{"from", size(mine)}, {"to", size(theirs)}};
            if (theirs[from.tri]) notes.push_back("the way back works: the only link is one-way (a drop)");
            // where the two islands come nearest: corners of one against corners of the other, by 256-unit squares
            std::unordered_map<std::int64_t, std::vector<std::uint32_t>> squares;
            const auto key = [](int x, int y) { return static_cast<std::int64_t>(x) << 32 | static_cast<std::uint32_t>(y); };
            const auto sq = [](float v) { return static_cast<int>(std::floor(v / 256)); };
            for (std::uint32_t t = 0; t < g.owner.size(); ++t)
                if (theirs[t] && !mine[t]) { const Vec3 c = g.Center(t); squares[key(sq(c.x), sq(c.y))].push_back(t); }
            struct Gap { float d = std::numeric_limits<float>::max(); Vec3 p, q; std::uint32_t t = 0, u = 0; } gap;
            for (std::uint32_t t = 0; t < g.owner.size(); ++t) {
                if (!mine[t]) continue;
                for (int i = 0; i < 3; ++i) {
                    if (g.Across(t, i).to != kNowhere) continue;   // only the rim of the island
                    const Vec3 p = (g.Corner(t, i) + g.Corner(t, (i + 1) % 3)) / 2.0f;
                    for (int x = sq(p.x) - 2; x <= sq(p.x) + 2; ++x)
                        for (int y = sq(p.y) - 2; y <= sq(p.y) + 2; ++y) {
                            const auto it = squares.find(key(x, y));
                            if (it == squares.end()) continue;
                            for (const auto u : it->second) {
                                const Vec3 q = Nearest(p, g.Corner(u, 0), g.Corner(u, 1), g.Corner(u, 2));
                                if (const float d = q.GetDistance(p); d < gap.d) gap = {d, p, q, t, u};
                            }
                        }
                }
            }
            if (gap.d < std::numeric_limits<float>::max())
                out["nearestGap"] = {{"distance", R(gap.d)}, {"height", R(gap.q.z - gap.p.z)}, {"from", Pos(gap.p)}, {"to", Pos(gap.q)}, {"fromMesh", MeshName(g, gap.t)}, {"toMesh", MeshName(g, gap.u)}};
            else
                notes.push_back("the two sides never come within 512 units of each other");
            if (leaves) notes.push_back("the ground goes on into areas that are not loaded: a way round through them is possible");
        }
        if (!notes.empty()) out["notes"] = std::move(notes);
        return out;
    }
}
