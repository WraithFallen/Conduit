#include "PathCheck.h"
#include "Helpers.h"
#include "TriGap.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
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
                const auto& tri = Tri(t);
                const auto f = tri.triangleFlags;
                const auto n = meshes[owner[t]].nav->vertices.size();
                if (tri.vertices[0] >= n || tri.vertices[1] >= n || tri.vertices[2] >= n) return false;   // names a corner that does not exist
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

        bool Ledge(RE::EDGE_EXTRA_INFO_TYPE k) { return k == RE::EDGE_EXTRA_INFO_TYPE::kLedgeUp || k == RE::EDGE_EXTRA_INFO_TYPE::kLedgeDown; }

        // The nearest point of a triangle to p
        Vec3 Nearest(const Vec3& p, const Vec3& a, const Vec3& b, const Vec3& c) {
            const auto q = TriGap::OnTriangle({p.x, p.y, p.z}, {{{a.x, a.y, a.z}, {b.x, b.y, b.z}, {c.x, c.y, c.z}}});
            return {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z)};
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
                    if (!drops && Ledge(s.kind)) continue;
                    in[s.to] = 1;
                    todo.push_back(s.to);
                }
            }
            return in;
        }

        std::vector<RE::TESObjectCELL*> LoadedCells() {
            std::vector<RE::TESObjectCELL*> cells;
            const auto* tes = RE::TES::GetSingleton();
            if (tes->interiorCell) cells.push_back(tes->interiorCell);
            else if (auto* grid = tes->gridCells)
                for (std::uint32_t x = 0; x < grid->length; ++x)
                    for (std::uint32_t y = 0; y < grid->length; ++y)
                        if (auto* c = grid->GetCell(x, y)) cells.push_back(c);
            return cells;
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

        // Coordinates mean nothing across spaces: a room's 0,0,0 is not the town's.
        std::string OtherSpace(RE::TESObjectREFR* ref) {
            const auto* tes = RE::TES::GetSingleton();
            auto* cell = ref->GetParentCell();
            if (!cell) cell = ref->GetSaveParentCell();
            if (!cell || !Helpers::FormReadable(cell)) return "it is in no loaded place";
            if (tes->interiorCell ? cell == tes->interiorCell : cell->IsExteriorCell() && ref->GetWorldspace() == RE::PlayerCharacter::GetSingleton()->GetWorldspace()) return {};
            const RE::TESForm* place = cell->IsInteriorCell() ? static_cast<const RE::TESForm*>(cell) : ref->GetWorldspace();
            return "it is in another place" + (place ? std::format(" ({} {:08X})", Helpers::EditorId(place), place->GetFormID()) : std::string());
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
            if (const auto why = OtherSpace(ref); !why.empty()) { error = std::format("{}: {:08X}: {}, and only the ground around the player is loaded", key, ref->GetFormID(), why); return false; }
            out = ref->GetPosition();
            said = std::format("{} {:08X}", Helpers::GetRefName(ref), ref->GetFormID());
            return true;
        }
    }

    // ---- links, live ----
    // Something else may read the navmesh meanwhile, so every change is made in an order meant to leave a reader the old state
    // or the new one: an open edge is "no neighbour" whatever its flag says, a grown list is
    // published as a finished copy, and the old list is left alone (a few hundred bytes, until the game closes).
    namespace {
        struct LinkEdit { RE::FormID mesh; const void* data; std::uint16_t tri; int edge; std::uint16_t was, now; bool wasFlag, nowFlag; };
        std::vector<LinkEdit> g_links;   // newest last

        void SetEdge(RE::BSNavmeshTriangle& t, int edge, std::uint16_t to, bool flag) {
            std::atomic_ref<std::uint16_t> n(t.triangles[edge]);
            std::atomic_ref<std::uint16_t> f(reinterpret_cast<std::uint16_t&>(t.triangleFlags));
            n.store(kNone);
            if (flag) f.fetch_or(static_cast<std::uint16_t>(1 << edge)); else f.fetch_and(static_cast<std::uint16_t>(~(1 << edge)));
            n.store(to);
        }

        // The index of a new link in the mesh's list
        std::uint16_t AddExtra(RE::NavMesh* nav, const RE::BSNavmeshEdgeExtraInfo& x) {
            struct Raw { RE::BSNavmeshEdgeExtraInfo* data; std::uint32_t capacity, pad; std::uint32_t size, pad2; };   // BSTArray
            static_assert(sizeof(Raw) == sizeof(nav->extraEdgeInfo));
            auto& a = reinterpret_cast<Raw&>(nav->extraEdgeInfo);
            if (a.size >= 0x7FFF) return kNone;
            if (a.size == a.capacity) {
                const auto more = a.capacity + 8;
                auto* d = static_cast<RE::BSNavmeshEdgeExtraInfo*>(RE::malloc(more * sizeof(RE::BSNavmeshEdgeExtraInfo)));
                if (!d) return kNone;
                if (a.size) std::memcpy(d, a.data, a.size * sizeof(*d));
                std::atomic_ref(a.data).store(d);
                a.capacity = more;
            }
            a.data[a.size] = x;
            return static_cast<std::uint16_t>(std::atomic_ref(a.size).fetch_add(1));
        }

        Spot FindOn(const Ground& g, const Vec3& p, RE::FormID only) {
            if (!only) return Find(g, p, false);
            Spot best;
            const auto it = g.byId.find(only);
            if (it == g.byId.end()) return best;
            const auto& m = g.meshes[it->second];
            for (std::uint32_t t = m.first; t < m.first + m.nav->triangles.size(); ++t) {
                if (!g.Usable(t, false)) continue;
                const Vec3 q = Nearest(p, g.Corner(t, 0), g.Corner(t, 1), g.Corner(t, 2));
                if (const float d = q.GetDistance(p); d < best.off) best = {t, q, d};
            }
            return best;
        }

        Vec3 Middle(const Ground& g, std::uint32_t t, int e) { return (g.Corner(t, e) + g.Corner(t, (e + 1) % 3)) / 2.0f; }

        // The edge of t that faces p; open edges only when asked
        int Edge(const Ground& g, std::uint32_t t, const Vec3& p, bool open) {
            int best = -1;
            float d = std::numeric_limits<float>::max();
            for (int e = 0; e < 3; ++e) {
                if (open && g.Tri(t).triangles[e] != kNone) continue;
                const Vec3 a = g.Corner(t, e), b = g.Corner(t, (e + 1) % 3), ab = b - a;
                const float len = ab.Dot(ab);
                const Vec3 q = a + ab * (len > 0 ? std::clamp((p - a).Dot(ab) / len, 0.0f, 1.0f) : 0.0f);
                if (const float x = q.GetDistance(p); x < d) d = x, best = e;
            }
            return best;
        }

        void Set(const Ground& g, std::uint32_t t, int e, std::uint16_t to, bool flag) {
            const auto& m = g.meshes[g.owner[t]];
            const auto i = static_cast<std::uint16_t>(t - m.first);
            auto& tri = m.nav->triangles[i];
            g_links.push_back({m.nav->GetFormID(), m.nav->triangles.data(), i, e, tri.triangles[e], to, (tri.triangleFlags.underlying() >> e & 1) != 0, flag});
            SetEdge(tri, e, to, flag);
        }

        bool Join(const Ground& g, std::uint32_t t, int e, std::uint32_t u, int back) {
            if (g.owner[t] == g.owner[u]) { Set(g, t, e, static_cast<std::uint16_t>(u - g.meshes[g.owner[u]].first), false); return true; }
            RE::BSNavmeshEdgeExtraInfo x{};
            x.type = RE::EDGE_EXTRA_INFO_TYPE::kPortal;
            x.portal.otherMeshID = g.meshes[g.owner[u]].nav->GetFormID();
            x.portal.triangle = static_cast<std::uint16_t>(u - g.meshes[g.owner[u]].first);
            x.portal.edgeIndex = static_cast<std::int8_t>(back);
            const auto n = AddExtra(g.meshes[g.owner[t]].nav, x);
            if (n == kNone) return false;
            Set(g, t, e, n, true);
            return true;
        }

        json Side(const Ground& g, std::uint32_t t, int e) {
            json j = MeshName(g, t);
            j["edge"] = e;
            j["pos"] = Pos(e < 0 ? g.Center(t) : Middle(g, t, e));
            if (e < 0) return j;
            const auto s = g.Across(t, e);
            const auto n = g.Tri(t).triangles[e];
            if (n == kNone) j["leadsTo"] = nullptr;
            else if (s.to != kNowhere) { j["leadsTo"] = MeshName(g, s.to); if (s.kind != RE::EDGE_EXTRA_INFO_TYPE::kInvalid) j["portalEdge"] = g.meshes[g.owner[t]].nav->extraEdgeInfo[n].portal.edgeIndex; }
            else j["leadsTo"] = s.unloaded ? "a navmesh that is not loaded" : "a triangle that does not exist";
            return j;
        }
    }

    json EditLink(const json& params) {
        const std::string op = params.value("op", std::string("look"));
        if (op == "revert") {
            int back = 0, gone = 0;
            for (; !g_links.empty(); g_links.pop_back()) {   // newest first
                const auto& l = g_links.back();
                auto* form = RE::TESForm::LookupByID(l.mesh);
                auto* nav = form ? form->As<RE::NavMesh>() : nullptr;
                if (!nav || nav->triangles.data() != l.data || l.tri >= nav->triangles.size() || nav->triangles[l.tri].triangles[l.edge] != l.now) { ++gone; continue; }
                SetEdge(nav->triangles[l.tri], l.edge, l.was, l.wasFlag);
                ++back;
            }
            return {{"edgesPutBack", back}, {"alreadyGone", gone}};
        }
        if (op != "look" && op != "join" && op != "cut") return {{"error", "op is look, join, cut or revert"}};
        if (!RE::TES::GetSingleton() || !RE::PlayerCharacter::GetSingleton()->GetParentCell()) return {{"error", "no place is loaded"}};
        Vec3 a, b;
        json saidA, saidB;
        std::string error;
        if (!Point(params, "from", a, saidA, error) || !Point(params, "to", b, saidB, error)) return {{"error", error}};
        RE::FormID onlyA = 0, onlyB = 0;
        try {
            if (const auto m = params.value("fromMesh", std::string()); !m.empty()) onlyA = Helpers::ParseFormId(m);
            if (const auto m = params.value("toMesh", std::string()); !m.empty()) onlyB = Helpers::ParseFormId(m);
        } catch (...) { return {{"error", "fromMesh / toMesh: a navmesh FormID"}}; }
        Ground g;
        for (auto* c : LoadedCells()) g.Add(c);
        const auto x = FindOn(g, a, onlyA), y = FindOn(g, b, onlyB);
        if (x.tri == kNowhere || y.tri == kNowhere) return {{"error", "no usable triangle there, or that navmesh is not loaded"}};
        if (x.tri == y.tri) return {{"error", "both points are on the same triangle"}, {"triangle", MeshName(g, x.tri)}};

        if (op == "cut") {
            int cut = 0;
            for (const auto& [t, u] : {std::pair{x.tri, y.tri}, std::pair{y.tri, x.tri}})
                for (int e = 0; e < 3; ++e) if (g.Across(t, e).to == u) { Set(g, t, e, kNone, false); ++cut; }
            if (!cut) return {{"error", "these two triangles are not linked"}, {"from", Side(g, x.tri, Edge(g, x.tri, y.at, false))}, {"to", Side(g, y.tri, Edge(g, y.tri, x.at, false))}};
            return {{"edgesCut", cut}, {"from", MeshName(g, x.tri)}, {"to", MeshName(g, y.tri)}, {"undo", "op=revert"}};
        }

        // each side's edge that faces the other, open ones first
        const Vec3 mid = (x.at + y.at) / 2.0f;
        int e = Edge(g, x.tri, mid, true), f = Edge(g, y.tri, mid, true);
        json out = {{"from", Side(g, x.tri, e >= 0 ? e : Edge(g, x.tri, mid, false))}, {"to", Side(g, y.tri, f >= 0 ? f : Edge(g, y.tri, mid, false))}};
        for (int i = 0; i < 3; ++i) {   // a link that is there already is what matters here, either way
            if (g.Across(x.tri, i).to == y.tri) { out["alreadyLinked"] = true; out["from"] = Side(g, x.tri, i); e = -1; }
            if (g.Across(y.tri, i).to == x.tri) { out["linkedBack"] = true; out["to"] = Side(g, y.tri, i); }
        }
        if (e >= 0) {   // how well the two edges meet
            const int o = f >= 0 ? f : Edge(g, y.tri, mid, false);
            const Vec3 p = Middle(g, x.tri, e), q = Nearest(p, g.Corner(y.tri, 0), g.Corner(y.tri, 1), g.Corner(y.tri, 2));
            out["gap"] = {{"distance", R(p.GetDistance(q))}, {"height", R(q.z - p.z)}, {"edgeMiddlesApart", R(p.GetDistance(Middle(g, y.tri, o)))}};
            if (op == "join" && p.GetDistance(q) > 64 && !params.value("force", false)) { out["error"] = "the edges are more than 64 units apart: people would walk through the air (force=true does it anyway)"; return out; }
        }
        if (op == "look") return out;
        if (out.contains("alreadyLinked")) { out["error"] = "these two triangles are linked already"; return out; }
        if (e < 0) { out["error"] = "the first triangle has no open edge: every side already leads somewhere"; return out; }
        const bool oneWay = params.value("oneWay", false) || f < 0;
        const bool there = Join(g, x.tri, e, y.tri, f >= 0 ? f : Edge(g, y.tri, mid, false));
        if (!there || (!oneWay && !Join(g, y.tri, f, x.tri, e))) {
            if (there) {   // no half links
                const auto l = g_links.back();
                SetEdge(g.meshes[g.owner[x.tri]].nav->triangles[l.tri], l.edge, l.was, l.wasFlag);
                g_links.pop_back();
            }
            out["error"] = "the navmesh's link list is full";
            return out;
        }
        out["joined"] = oneWay ? "one way, from the first to the second" : "both ways";
        if (oneWay && f < 0) out["note"] = "the second triangle has no open edge, so there is no way back over this link";
        out["from"] = Side(g, x.tri, e);
        if (!oneWay) out["to"] = Side(g, y.tri, f);
        out["undo"] = "op=revert";
        return out;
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
        const auto cells = LoadedCells();
        for (auto* c : cells) g.Add(c);
        if (g.owner.empty()) return {{"error", "no navmesh is loaded here: nobody can walk in this place by themselves"}};

        const Spot from = Find(g, a, large), to = Find(g, b, large);
        json out = {{"from", {{"what", saidA}, {"pos", Pos(a)}, {"offNavmesh", R(from.off)}}}, {"to", {{"what", saidB}, {"pos", Pos(b)}, {"offNavmesh", R(to.off)}}},
                    {"loaded", {{"navmeshes", g.meshes.size()}, {"triangles", g.owner.size()}}}};
        if (from.tri == kNowhere || to.tri == kNowhere) return {{"error", "no usable triangle here"}};
        out["from"].update(MeshName(g, from.tri));
        out["to"].update(MeshName(g, to.tri));
        constexpr float kFar = 48;   // farther than this from any navmesh, the point itself is not on it (a neighbouring area may not be loaded)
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
                const bool ledge = Ledge(s.kind);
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
            // what can be reached from here, and from where the goal can be reached: one-way links count the way they lead
            const auto mine = Reach(g, from.tri, large, drops);
            const auto theirs = TriGap::CanReach(to.tri, static_cast<std::uint32_t>(g.owner.size()), 3, [&](std::uint32_t t, int e) -> std::int64_t {
                if (!g.Usable(t, large)) return -1;
                const auto s = g.Across(t, e);
                return s.to != kNowhere && g.Usable(s.to, large) && (drops || !Ledge(s.kind)) ? static_cast<std::int64_t>(s.to) : -1;
            });
            const auto size = [](const std::vector<std::uint8_t>& v) { return std::count(v.begin(), v.end(), std::uint8_t{1}); };
            out["reachableTriangles"] = {{"from", size(mine)}, {"to", size(theirs)}};
            if (Reach(g, to.tri, large, drops)[from.tri]) notes.push_back("the way back works: somewhere on it is a one-way link (a drop, or a link that is missing in one direction)");
            // where the two sides come nearest, over the whole triangles
            std::vector<std::uint32_t> names[2];
            std::vector<TriGap::Tri> tris[2];
            for (std::uint32_t t = 0; t < g.owner.size(); ++t)
                for (int side = 0; side < 2; ++side)
                    if ((side ? theirs : mine)[t]) {
                        names[side].push_back(t);
                        TriGap::Tri x;
                        for (int i = 0; i < 3; ++i) { const Vec3 c = g.Corner(t, i); x.p[i] = {c.x, c.y, c.z}; }
                        tris[side].push_back(x);
                    }
            const auto gap = TriGap::Nearest(tris[0], tris[1]);   // both hold at least their own end
            const auto t = names[0][gap.a], u = names[1][gap.b];
            const auto at = [](const TriGap::V& v) { return json{ std::round(v.x), std::round(v.y), std::round(v.z) }; };
            out["nearestGap"] = {{"distance", std::round(std::sqrt(gap.d2) * 10.0) / 10.0}, {"height", std::round((gap.q.z - gap.p.z) * 10.0) / 10.0}, {"from", at(gap.p)},
                {"to", at(gap.q)}, {"fromMesh", MeshName(g, t)}, {"toMesh", MeshName(g, u)}};
            if (gap.d2 < 0.01) notes.push_back("the two sides touch there: a link may be missing, lead one way, or be a jump that drops=false leaves out");
            if (leaves) notes.push_back("the ground goes on into areas that are not loaded: a way round through them is possible");
        }
        if (!notes.empty()) out["notes"] = std::move(notes);
        return out;
    }
}
