// C: Conduit front for the ported Where Is It index. The index code under whereisit/ is
// Where Is It 1.0.0 by uniwars (GPL-3.0, Nexus 202945); this file only drives it and turns its results into JSON.

#include "WhereIsIt.h"
#include "TaskQueue.h"

#include "whereisit/PCH.h"
#include "whereisit/Catalog.h"
#include "whereisit/Search.h"
#include "whereisit/Threads.h"
#include "whereisit/World.h"

#include <chrono>
#include <cstdio>
#include <thread>

namespace Conduit::WhereIsIt
{
    namespace
    {
        const char* KindName(ifd::search::Kind k)
        {
            static const char* names[] = { "world", "container", "npc", "vendor", "recipe", "harvest", "spid", "cid" };
            const auto i = static_cast<std::size_t>(k);
            return i < std::size(names) ? names[i] : "?";
        }

        std::string Hex(RE::FormID id)
        {
            char b[16];
            std::snprintf(b, sizeof(b), "%08X", id);
            return b;
        }

        std::string NameOf(RE::FormID id)
        {
            if (auto* f = RE::TESForm::LookupByID(id)) {
                const char* n = f->GetName();
                if (n && *n) return n;
                if (const char* e = f->GetFormEditorID(); e && *e) return e;
            }
            return Hex(id);
        }

        json Places(const std::vector<ifd::world::Place>& a_places, int a_limit)
        {
            json arr = json::array();
            int n = 0;
            for (const auto& p : a_places) {
                if (n++ >= a_limit) break;
                const auto* cell = ifd::world::Cell(p.cell);
                arr.push_back({ { "ref", Hex(p.ref) }, { "base", Hex(p.base) }, { "cell", Hex(p.cell) },
                    { "cellEditorId", cell ? cell->edid : "" }, { "worldspace", p.world ? Hex(p.world) : "" },
                    { "interior", cell ? cell->interior : p.world == 0 }, { "pos", { p.pos.x, p.pos.y, p.pos.z } },
                    { "initiallyDisabled", p.InitiallyDisabled() }, { "actor", p.actor } });
            }
            return arr;
        }

        json Recipe(const ifd::search::Recipe& r)
        {
            json parts = json::array();
            for (const auto& p : r.parts) parts.push_back({ { "item", Hex(p.item) }, { "name", p.name }, { "count", p.count } });
            json conds = json::array();
            for (const auto& c : r.conditions) conds.push_back(c.text);
            return { { "cobj", Hex(r.cobj) }, { "created", Hex(r.created) }, { "createdName", r.createdName }, { "yield", r.yield },
                { "bench", r.bench }, { "temper", r.temper }, { "parts", parts }, { "conditions", conds } };
        }

        // every list is capped at the caller's limit; the full count goes beside it as <name>Count
        json Loot(const std::vector<ifd::search::Loot>& a_loot, int a_limit)
        {
            json arr = json::array();
            int n = 0;
            for (const auto& l : a_loot) {
                if (n++ >= a_limit) break;
                arr.push_back({ { "item", Hex(l.item) }, { "name", NameOf(l.item) }, { "chance", l.chance }, { "minLevel", l.minLevel }, { "count", l.count } });
            }
            return arr;
        }

        RE::FormID ParseId(const std::string& s)
        {
            std::string h = s;
            if (h.rfind("0x", 0) == 0 || h.rfind("0X", 0) == 0) h = h.substr(2);
            if (h.empty() || h.size() > 8 || h.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) return 0;
            return static_cast<RE::FormID>(std::stoul(h, nullptr, 16));
        }
    }

    int LiveThreads() { return ifd::LiveThreads(); }

    json Item(const std::string& query, int placeLimit, int timeoutMs, int listLimit)
    {
        // 1. resolve and start, on the game thread (catalog, world snapshot and Start all read live game data)
        json start = TaskQueue::RunOnGameThread([query]() -> json {
            ifd::catalog::EnsureBuilt();
            ifd::world::EnsureBuilt();
            RE::FormID id = ParseId(query);
            json alts = json::array();
            if (!id || !ifd::catalog::Find(id)) {
                auto hits = ifd::catalog::Suggest(query, 0xFFFFFFFFu, 6);
                if (hits.empty()) return json{ { "error", "no item matches '" + query + "'" } };
                id = hits.front()->id;
                for (std::size_t i = 1; i < hits.size(); ++i) alts.push_back({ { "id", Hex(hits[i]->id) }, { "name", hits[i]->name }, { "plugin", hits[i]->plugin } });
            }
            const auto gen = ifd::search::Start(id);
            const auto* it = ifd::catalog::Find(id);
            return json{ { "target", id }, { "gen", gen }, { "name", it ? it->name : NameOf(id) }, { "plugin", it ? it->plugin : "" }, { "alternatives", alts } };
        }, 20000);  // the first call builds the item catalog
        if (start.contains("error")) return start;
        const RE::FormID target = start["target"].get<RE::FormID>();
        // wait for THIS request's result (a failed rerun used to hand back the older result)
        std::uint64_t want = start["gen"].get<std::uint64_t>();

        // 2. wait for the search (and, on the first call, the world index) off the game thread
        const auto t0 = std::chrono::steady_clock::now();
        const auto elapsed = [&] { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(); };
        std::shared_ptr<const ifd::search::Result> r;
        bool rerun = false;
        while (elapsed() < timeoutMs) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (ifd::search::Busy()) continue;
            r = ifd::search::Current();
            if (!r || r->target != target || r->gen != want) { r.reset(); continue; }
            if (r->placesPending && !rerun && ifd::world::GetState() != ifd::world::State::kFailed) {
                if (ifd::world::GetState() != ifd::world::State::kReady) continue;
                rerun = true;  // the world index finished after the search: run it once more for the places
                json again = TaskQueue::RunOnGameThread([target]() -> json { return json{ { "gen", ifd::search::Start(target) } }; });
                if (again.contains("gen")) want = again["gen"].get<std::uint64_t>();
                r.reset();
                continue;
            }
            break;
        }
        json out = { { "item", Hex(target) }, { "name", start["name"] }, { "plugin", start["plugin"] }, { "alternatives", start["alternatives"] },
            { "worldIndex", ifd::world::Summary() } };
        // a result still waiting on places at the deadline is a timeout too, not a finished answer
        if (r && r->placesPending && elapsed() >= timeoutMs) {
            out["timedOut"] = true;
        }
        if (!r || r->target != target) {
            out["timedOut"] = true;
            out["worldIndexProgress"] = ifd::world::Progress();
            return out;
        }
        json sources = json::array();
        for (const auto& s : r->sources) {
            if (static_cast<int>(sources.size()) >= listLimit) break;
            json j = { { "kind", KindName(s.kind) }, { "holder", Hex(s.holder) }, { "title", s.title }, { "detail", s.detail },
                { "chance", s.chance }, { "minLevel", s.minLevel }, { "guaranteed", s.guaranteed }, { "count", s.count },
                { "variants", s.variants }, { "placeCount", s.places.size() }, { "places", Places(s.places, placeLimit) } };
            if (s.grouped) j["members"] = s.members;
            if (!s.npcs.empty()) j["npcs"] = s.npcs;
            if (s.kind == ifd::search::Kind::kRecipe) j["recipe"] = Recipe(s.recipe);
            sources.push_back(std::move(j));
        }
        json usedIn = json::array(), temper = json::array();
        for (const auto& x : r->usedIn) { if (static_cast<int>(usedIn.size()) >= listLimit) break; usedIn.push_back(Recipe(x)); }
        for (const auto& x : r->temper) { if (static_cast<int>(temper.size()) >= listLimit) break; temper.push_back(Recipe(x)); }
        out.update({ { "playerLevel", r->playerLevel }, { "listLimit", listLimit },
            { "sourceCount", r->sources.size() }, { "usedInCount", r->usedIn.size() }, { "temperCount", r->temper.size() },
            { "sources", sources }, { "usedIn", usedIn }, { "temper", temper },
            { "placesPending", r->placesPending }, { "searchMs", r->ms } });
        if (sources.empty()) out["note"] = "no source in this load order: quest, script or console only";
        return out;
    }

    json Npc(const std::string& query, int placeLimit, int listLimit)
    {
        ifd::catalog::EnsureBuilt();
        ifd::world::EnsureBuilt();
        const ifd::catalog::Npc* npc = nullptr;
        if (RE::FormID id = ParseId(query)) npc = ifd::catalog::NpcOf(id);
        if (!npc) npc = ifd::catalog::NpcNamed(query);
        json alts = json::array();
        if (!npc) {
            auto hits = ifd::catalog::SuggestNpcs(query, 6);
            if (hits.empty()) return json{ { "error", "no NPC matches '" + query + "'" } };
            npc = hits.front();
            for (std::size_t i = 1; i < hits.size(); ++i) alts.push_back(hits[i]->name);
        }
        const auto page = ifd::search::InspectNpc(npc->ids);
        return { { "name", page.name }, { "unique", page.unique }, { "bases", page.bases }, { "plugin", page.plugin },
            { "race", page.race }, { "class", page.cls }, { "female", page.female }, { "essential", page.essential },
            { "protected", page.protect }, { "levelsWithPlayer", page.levelMult }, { "level", page.level },
            { "levelMin", page.levelMin }, { "levelMax", page.levelMax }, { "playerLevel", page.playerLevel },
            { "listLimit", listLimit }, { "wornCount", page.worn.size() }, { "carriedCount", page.carried.size() },
            { "deathItemCount", page.death.size() }, { "soldCount", page.sold.size() },
            { "worn", Loot(page.worn, listLimit) }, { "carried", Loot(page.carried, listLimit) }, { "deathItem", Loot(page.death, listLimit) },
            { "sold", Loot(page.sold, listLimit) }, { "placeCount", page.places.size() }, { "places", Places(page.places, placeLimit) },
            { "alternatives", alts }, { "worldIndexReady", ifd::world::GetState() == ifd::world::State::kReady } };
    }
}
