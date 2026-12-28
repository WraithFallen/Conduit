#include "TaskQueue.h"
#include "WorldManager.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <format>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <cctype>
#include <vector>

namespace Conduit::WorldManager {

    // collision state Conduit has set per ref (the engine exposes no getter here); read by GetToggleState
    static std::unordered_map<RE::FormID, bool> g_collisionState;

    using json = nlohmann::json;

    static RE::TESObjectREFR* FindMapMarker(const std::string& query, std::string& foundName);

    // SkyLink upstream BUG-072 (MIT): mark where the player stands before a move, so Teleport("back") can return there.
    // The marker is a plain XMarker placed persistent at the player; the server keeps the newest id and deletes the old
    // one on the next trip, so at most one marker lives in the save.
    // the PLUGIN owns the one start marker. No caller supplies an id, so a foreign XMarker can never be
    // moved to or deleted, and every new trip deletes the previous marker here (no server-side pointer to lose).
    // Forgotten on every load / new game (Main.cpp): a marker from another save is never trusted. Worst case, one marker
    // saved between a trip and its `back` stays in that save.
    static RE::FormID g_startMarker = 0;

    void ForgetStartMarker() { g_startMarker = 0; }

    static RE::TESObjectREFR* LiveStartMarker() {
        if (!g_startMarker) return nullptr;
        auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_startMarker);
        if (!ref || ref->IsDisabled() || ref->IsDeleted() || !ref->GetBaseObject() ||
            ref->GetBaseObject()->GetFormID() != 0x0000003B)
            return nullptr;
        return ref;
    }

    json DeleteRef(const std::string& refFormIdHex);

    static json MarkStartSpot() {
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* xmarker = RE::TESForm::LookupByID<RE::TESBoundObject>(0x0000003B);
        if (!player || !xmarker) return nullptr;
        if (LiveStartMarker()) DeleteRef(std::format("{:08X}", g_startMarker));   // native Delete path
        g_startMarker = 0;
        auto marker = player->PlaceObjectAtMe(xmarker, true);
        if (!marker) return nullptr;
        marker->data.angle = player->data.angle;
        g_startMarker = marker->GetFormID();
        return std::format("{:08X}", g_startMarker);
    }

    json Teleport(const std::string& cellId) {
        // coc is kept for real cell EditorIDs: it handles the cell loading/transition logic (loading screens, cell
        // attach, navmesh). a location WORD ("dragonbridge") is not a cell EditorID, and
        // coc then did nothing while the tool reported success. Now: a CELL EditorID -> coc; otherwise the map marker
        // whose name matches every word -> MoveTo it; otherwise an explicit error (use find_cell).
        auto* form = RE::TESForm::LookupByEditorID(cellId);
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};
        if (form && form->Is(RE::FormType::Cell)) {
            json markerId = MarkStartSpot();
            // SkyLink upstream BUG-071 (MIT): coc runs the loading screen inside the call, so a slow load timed the
            // request out although the move worked. Start it on the next frame and answer at once; the server waits for
            // the cell to change.
            if (SKSE::GetTaskInterface()) {
                // the reply only acknowledges scheduling; the command's own error is logged here
                TaskQueue::Post([cellId]() {   // counted
                    // Not the console's coc: during a console command every condition the load checks prints its result
                    // to the console, 4 s of nothing else for Riverwood. Same engine function, no console.
                    auto* pc = RE::PlayerCharacter::GetSingleton();
                    if (!pc || !pc->CenterOnCell(cellId.c_str())) SKSE::log::warn("deferred coc {} failed", cellId);
                });
                return {{"moving", true}, {"cell", cellId}, {"method", "coc"}, {"markerId", markerId}};
            }
            auto result = Helpers::ExecuteConsoleCommand("coc " + cellId);
            result["cell"] = cellId;
            result["method"] = "coc";
            result["markerId"] = markerId;
            return result;
        }
        std::string name;
        auto* marker = FindMapMarker(cellId, name);
        if (!marker) {
            return {{"error", "'" + cellId + "' is neither a cell EditorID nor a map marker name; use find_cell"}};
        }
        json markerId = MarkStartSpot();
        player->MoveTo(marker);
        return {{"method", "map_marker"}, {"marker", name}, {"markerRef", std::format("{:08X}", marker->GetFormID())},
                {"markerId", markerId}};
    }

    json PlaceAtPlayer(const std::string& baseIdHex, int count, int level) {
        // Like the console's player.placeatme, but answers with the references it created, so a caller can act on exactly
        // what it spawned (the console form returns nothing). Takes any bound object; a leveled NPC or
        // item list is rolled first, as Papyrus PlaceAtMe does (leveled spawns).
        RE::FormID id = 0;
        try { id = static_cast<RE::FormID>(std::stoul(baseIdHex, nullptr, 16)); } catch (...) {}
        auto* base = id ? RE::TESForm::LookupByID<RE::TESBoundObject>(id) : nullptr;
        if (!base) return {{"error", "'" + baseIdHex + "' is not a placeable base form"}};
        if (base->Is(RE::FormType::LeveledSpell))
            return {{"error", "'" + baseIdHex + "' is a leveled spell list, not something placeable"}};
        if (base->Is(RE::FormType::Spell) || base->Is(RE::FormType::Enchantment))   // scrolls/potions stay placeable
            return {{"error", "'" + baseIdHex + "' is a spell or enchantment, not something placeable"}};
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};
        count = std::clamp(count, 1, 10);
        RE::TESLeveledList* list = nullptr;
        if (auto* lc = base->As<RE::TESLevCharacter>()) list = lc;
        else if (auto* li = base->As<RE::TESLevItem>()) list = li;
        if (list) {
            // The game's own roll of a leveled list, as PlaceAtMe makes it.
            // level: the caller's, else the player's (Papyrus passes the target ref's calc level; the target is the
            // player here). Nested lists recurse inside the engine, so rolledFrom names the list we were given.
            const int lvl = level > 0 ? std::clamp(level, 1, 0xFFFF) : static_cast<int>(player->GetLevel());
            RE::BSScrapArray<RE::CALCED_OBJECT> rolled;
            list->CalculateCurrentFormList(static_cast<std::uint16_t>(lvl), static_cast<std::int16_t>(count), rolled, 0, true);
            json refs = json::array();
            json rolls = json::array();
            int placedTotal = 0;
            int attempts = 0;
            for (auto& c : rolled) {
                auto* f = c.form;
                // the count is a signed 32-bit number; CommonLib types it uint16 + pad, which reads 65536 as 0
                static_assert(offsetof(RE::CALCED_OBJECT, count) == 0x08 && sizeof(RE::CALCED_OBJECT) == 0x28);
                const std::int32_t n = *reinterpret_cast<const std::int32_t*>(reinterpret_cast<const std::byte*>(&c) + 0x08);
                json roll = {{"rolledBase", f ? std::format("{:08X}", f->GetFormID()) : "none"}, {"count", n}};
                if (f) {
                    if (const char* n = f->GetName(); n && n[0]) roll["name"] = Helpers::Utf8(n);
                    if (auto* file = f->GetFile(0)) roll["plugin"] = std::string(file->GetFilename());
                }
                rolls.push_back(roll);
                auto* bo = f ? f->As<RE::TESBoundObject>() : nullptr;
                for (std::int32_t k = 0; bo && k < n && placedTotal < 10 && attempts < 20; ++k) {   // attempts capped too
                    ++attempts;
                    auto ref = player->PlaceObjectAtMe(bo, false);
                    if (!ref) continue;
                    ++placedTotal;
                    json r = {{"refId", std::format("{:08X}", ref->GetFormID())}, {"rolledBase", roll["rolledBase"]},
                              {"rolledFrom", std::format("{:08X}", id)}, {"level", lvl}};
                    if (auto* b = ref->GetBaseObject()) r["baseId"] = std::format("{:08X}", b->GetFormID());
                    if (const char* n = ref->GetName(); n && n[0]) r["name"] = Helpers::Utf8(n);
                    refs.push_back(r);
                }
            }
            // An empty roll (chance-none, or no entry at or below the level) is a success with nothing placed: said
            // explicitly, so a caller never reads it as a failed call.
            return {{"placed", refs}, {"requested", count}, {"base", std::format("{:08X}", id)}, {"leveled", true},
                    {"level", lvl}, {"rolls", rolls}, {"emptyRoll", rolls.empty()}};
        }
        json refs = json::array();
        for (int i = 0; i < count; ++i) {
            auto ref = player->PlaceObjectAtMe(base, false);
            if (!ref) continue;
            json r = {{"refId", std::format("{:08X}", ref->GetFormID())}};
            if (auto* b = ref->GetBaseObject()) r["baseId"] = std::format("{:08X}", b->GetFormID());
            if (const char* n = ref->GetName(); n && n[0]) r["name"] = Helpers::Utf8(n);
            refs.push_back(r);
        }
        json out = {{"placed", refs}, {"requested", count}, {"base", std::format("{:08X}", id)}};
        if (refs.size() == 1) out["refId"] = refs[0]["refId"];
        return out;
    }

    json TeleportBack(bool move) {
        // move=false only discards the marker. Only the marker this plugin placed in this game qualifies.
        auto* ref = LiveStartMarker();
        if (!ref) return {{"error", "No starting spot is marked in this game (Teleport marks one; a load forgets it)."}};
        const auto hex = std::format("{:08X}", ref->GetFormID());
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (move) {
            if (!player) return {{"error", "Player not available"}};
            player->MoveTo(ref);
        }
        auto del = DeleteRef(hex);   // disable + native ObjectReference.Delete
        g_startMarker = 0;
        // MoveTo and the delete are requests; arrival is judged by the caller from the cell and position
        return {{"moveRequested", move}, {"markerId", hex}, {"deleteQueued", del.value("deleteQueued", false)}};
    }

    // SkyLink upstream BUG-014 (MIT): most weathers have no display name, and editor IDs are only kept in memory when a mod
    // such as powerofthree's Tweaks loads them. "name" is never blank: display name, then editor ID, then
    // "<category> weather <formId>".
    namespace {
        const char* WeatherCategory(const RE::TESWeather* weather) {
            const auto flags = weather->data.flags;
            if (flags.all(RE::TESWeather::WeatherDataFlag::kSnow)) return "snow";
            if (flags.all(RE::TESWeather::WeatherDataFlag::kRainy)) return "rain";
            if (flags.all(RE::TESWeather::WeatherDataFlag::kCloudy)) return "cloudy";
            if (flags.all(RE::TESWeather::WeatherDataFlag::kPleasant)) return "clear";
            return "other";
        }

        json DescribeWeather(RE::TESWeather* weather) {
            json w;
            const auto formId = std::format("{:08X}", weather->GetFormID());
            const char* displayName = weather->GetName();
            const char* editorId = weather->GetFormEditorID();
            const char* category = WeatherCategory(weather);
            w["formId"] = formId;
            w["category"] = category;
            if (displayName && displayName[0]) w["displayName"] = Helpers::Utf8(displayName);
            if (editorId && editorId[0]) w["editorId"] = editorId;
            if (auto* file = weather->GetFile(0)) w["mod"] = Helpers::Utf8(file->fileName);
            if (displayName && displayName[0]) w["name"] = Helpers::Utf8(displayName);
            else if (editorId && editorId[0]) w["name"] = editorId;
            else w["name"] = std::format("{} weather {}", category, formId);
            return w;
        }
    }

    json GetWeather() {
        auto* sky = RE::Sky::GetSingleton();
        if (!sky) return {{"error", "Sky not available"}};

        json result;
        if (sky->currentWeather) {
            auto current = DescribeWeather(sky->currentWeather);
            result["current"] = current["name"];
            result["currentFormId"] = current["formId"];
            result["currentWeather"] = current;
        }
        if (sky->lastWeather) {
            auto previous = DescribeWeather(sky->lastWeather);
            result["previous"] = previous["name"];
            result["previousWeather"] = previous;
        }
        if (auto* loc = RE::PlayerCharacter::GetSingleton() ? RE::PlayerCharacter::GetSingleton()->GetCurrentLocation() : nullptr)
            result["locationId"] = std::format("{:08X}", loc->GetFormID());   // ENB can give a location its own weather
        result["weatherPct"] = sky->currentWeatherPct;

        return result;
    }

    json SetWeather(const std::string& weatherFormIdOrName) {
        auto* sky = RE::Sky::GetSingleton();
        if (!sky) return {{"error", "Sky not available"}};

        // Try FormID first
        RE::TESWeather* weather = nullptr;
        try {
            auto formId = Helpers::ParseFormId(weatherFormIdOrName);
            weather = RE::TESForm::LookupByID<RE::TESWeather>(formId);
        } catch (...) {}

        // Try by category keyword (snow, rain, clear, cloudy) using weather data flags
        if (!weather) {
            std::string lower = weatherFormIdOrName;
            std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);

            // Map keywords to weather flags
            std::optional<RE::TESWeather::WeatherDataFlag> targetFlag;
            if (lower == "snow" || lower == "snowy") targetFlag = RE::TESWeather::WeatherDataFlag::kSnow;
            else if (lower == "rain" || lower == "rainy") targetFlag = RE::TESWeather::WeatherDataFlag::kRainy;
            else if (lower == "clear" || lower == "sunny" || lower == "pleasant") targetFlag = RE::TESWeather::WeatherDataFlag::kPleasant;
            else if (lower == "cloudy" || lower == "overcast" || lower == "cloud") targetFlag = RE::TESWeather::WeatherDataFlag::kCloudy;

            auto* dataHandler = RE::TESDataHandler::GetSingleton();
            if (dataHandler) {
                for (auto* form : dataHandler->GetFormArray<RE::TESWeather>()) {
                    if (!form) continue;

                    // Match by category flag
                    if (targetFlag.has_value() && form->data.flags.all(*targetFlag)) {
                        // Prefer Skyrim.esm weathers for basic categories
                        auto* file = form->GetFile(0);
                        if (file && std::string(file->fileName) == "Skyrim.esm") {
                            weather = form;
                            break;
                        }
                        if (!weather) weather = form;  // take first match as fallback
                        continue;
                    }

                    // Also try name/editorId/formId matching
                    std::string name = form->GetName() ? form->GetName() : "";
                    std::string lowerName = name;
                    std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(), ::tolower);

                    std::string editorId = form->GetFormEditorID() ? form->GetFormEditorID() : "";
                    std::string lowerEditorId = editorId;
                    std::transform(lowerEditorId.begin(), lowerEditorId.end(), lowerEditorId.begin(), ::tolower);

                    if ((!lowerName.empty() && lowerName.find(lower) != std::string::npos) ||
                        (!lowerEditorId.empty() && lowerEditorId.find(lower) != std::string::npos)) {
                        weather = form;
                        break;
                    }
                }
            }
        }

        if (!weather) return {{"error", "Weather not found: " + weatherFormIdOrName}};

        sky->ForceWeather(weather, true);
        return {{"set", true}, {"weather", DescribeWeather(weather)["name"]}, {"category", WeatherCategory(weather)},
                {"formId", std::format("{:08X}", weather->GetFormID())}};
    }

    json ListWeathers() {
        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) return {{"error", "Data handler not available"}};

        json weathers = json::array();

        for (auto* form : dataHandler->GetFormArray<RE::TESWeather>()) {
            if (!form) continue;
            try {
                json w = DescribeWeather(form);  // category from the weather's data flags; name never blank
                w["windSpeed"] = form->data.windSpeed;

                weathers.push_back(w);
            } catch (...) {
                continue;
            }
        }

        return {{"weathers", weathers}, {"count", weathers.size()}};
    }

    json GetCellInfo() {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};

        auto* cell = player->GetParentCell();
        if (!cell) return {{"error", "Cell not available"}};

        json result;
        result["name"] = cell->GetName() ? cell->GetName() : "unnamed";
        result["formId"] = std::format("{:08X}", cell->GetFormID());
        if (const char* eid = cell->GetFormEditorID(); eid && *eid) result["editorId"] = eid;
        result["isInterior"] = cell->IsInteriorCell();
        result["isExterior"] = cell->IsExteriorCell();

        auto* worldspace = player->GetWorldspace();
        if (worldspace) {
            result["worldspace"] = worldspace->GetName();
            result["worldspaceFormId"] = std::format("{:08X}", worldspace->GetFormID());
        }

        auto pos = player->GetPosition();
        result["posX"] = pos.x;
        result["posY"] = pos.y;
        result["posZ"] = pos.z;

        auto angle = player->GetAngle();
        result["angleX"] = angle.x;
        result["angleY"] = angle.y;
        result["angleZ"] = angle.z;

        return result;
    }

    static RE::TESObjectREFR* LookupRef(const std::string& hex);

    // expansion #6: a load door's link, resolved from the winning runtime data; null when the door has
    // none. problem: DEST_UNRESOLVED (no linked door), DEST_DISABLED / DEST_DELETED, NO_RETURN (the destination door's own
    // teleport leads to a DIFFERENT door); a destination with no teleport is one-way (no problem)
    static json DoorLink(RE::TESObjectREFR& ref) {
        auto* xt = ref.extraList.GetByType<RE::ExtraTeleport>();
        if (!xt || !xt->teleportData) return nullptr;
        json t;
        auto dest = xt->teleportData->linkedDoor.get();
        if (!dest) {
            t["destDoor"] = nullptr;
            t["problem"] = "DEST_UNRESOLVED";
        } else {
            t["destDoor"] = std::format("{:08X}", dest->GetFormID());
            t["destDisabled"] = dest->IsDisabled();
            t["destDeleted"] = dest->IsDeleted();
            if (auto* c = dest->GetParentCell()) {
                t["destCell"] = std::format("{:08X}", c->GetFormID());
                if (const char* e = c->GetFormEditorID(); e && e[0]) t["destCellEditorId"] = e;
            }
            auto* xb = dest->extraList.GetByType<RE::ExtraTeleport>();
            if (!xb || !xb->teleportData) {
                t["returns"] = "none";
            } else {
                auto back = xb->teleportData->linkedDoor.get();
                if (back && back.get() == &ref) t["returns"] = "here";
                else if (back) {
                    t["returns"] = "elsewhere";
                    t["returnsTo"] = std::format("{:08X}", back->GetFormID());
                } else t["returns"] = "unresolved";
            }
            if (dest->IsDeleted()) t["problem"] = "DEST_DELETED";
            else if (dest->IsDisabled()) t["problem"] = "DEST_DISABLED";
            else if (t["returns"] == "elsewhere" || t["returns"] == "unresolved") t["problem"] = "NO_RETURN";
        }
        if (auto* f = Helpers::DefiningFile(&ref)) t["plugin"] = std::string(f->GetFilename());
        return t;
    }

    // everything around the player with the details the console shows on a click, in one call.
    // Walks every loaded cell in range (the old version saw only the player's own cell, so outdoors it missed whatever
    // stood across a cell line) plus the worldspace's persistent cell. `screen` is where the object's box centre falls in
    // the current picture (0,0 top left, 1,1 bottom right); a wall in front does not remove it, but
    // `behind` then names the ref in the way.
    json GetNearbyObjects(const NearbyQuery& q) {
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* tes = RE::TES::GetSingleton();
        if (!player || !tes) return {{"error", "Player not available"}};
        if (!player->GetParentCell()) return {{"error", "Cell not available"}};

        auto lower = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        };
        const std::string type = lower(q.type), match = lower(q.match);

        RE::NiPoint3 center = player->GetPosition();
        if (!q.around.empty()) {
            auto* around = LookupRef(q.around);
            if (!around) return {{"error", "Reference not found: " + q.around}};
            center = around->GetPosition();
        }

        auto* camera = RE::Main::WorldRootCamera();
        // row-major world-to-clip matrix; w <= 0 is behind the camera
        auto project = [&](const RE::NiPoint3& p, float& sx, float& sy) {
            if (!camera) return false;
            const auto& m = camera->GetRuntimeData().worldToCam;
            const float w = m[3][0] * p.x + m[3][1] * p.y + m[3][2] * p.z + m[3][3];
            if (w <= 1e-4f) return false;
            sx = ((m[0][0] * p.x + m[0][1] * p.y + m[0][2] * p.z + m[0][3]) / w + 1.0f) * 0.5f;
            sy = 1.0f - ((m[1][0] * p.x + m[1][1] * p.y + m[1][2] * p.z + m[1][3]) / w + 1.0f) * 0.5f;
            return sx >= 0.0f && sx <= 1.0f && sy >= 0.0f && sy <= 1.0f;
        };

        struct Row { RE::TESObjectREFR* ref; float dist; std::string type; bool onScreen; float sx, sy; bool drawn; RE::NiPoint3 aim; };
        std::vector<Row> rows;
        std::unordered_set<RE::FormID> seen;  // a ref reachable through two cells is counted once
        std::size_t scanned = 0, hiddenDisabled = 0;

        std::function<RE::BSContainer::ForEachResult(RE::TESObjectREFR*)> visit;
        visit = [&](RE::TESObjectREFR* ref) -> RE::BSContainer::ForEachResult {
            constexpr auto kNext = RE::BSContainer::ForEachResult::kContinue;
            if (!ref || ref == player || !Helpers::FormReadable(ref)) return kNext;
            auto* base = ref->GetBaseObject();
            if (!base || !Helpers::FormReadable(base) || !seen.insert(ref->GetFormID()).second) return kNext;
            ++scanned;

            const auto ft = base->GetFormType();
            const std::string sig = lower(std::string(RE::FormTypeToString(ft)));
            std::string t;
            switch (ft) {
                case RE::FormType::Container: t = "container"; break;
                case RE::FormType::Door: t = "door"; break;
                case RE::FormType::Furniture: t = "furniture"; break;
                case RE::FormType::Activator: t = "activator"; break;
                case RE::FormType::Flora: t = "flora"; break;
                case RE::FormType::Light: t = "light"; break;
                case RE::FormType::Static: t = "static"; break;
                default: t = ref->As<RE::Actor>() ? "actor" : sig; break;
            }
            if (!type.empty() && type != "all" && type != t && type != sig) {
                const bool alias = (type == "chest" && t == "container") || (type == "plant" && t == "flora") ||
                                   (type == "crafting" && t == "furniture");
                if (!alias) return kNext;
            }

            if (!match.empty()) {
                bool hit = false;
                auto test = [&](const char* s) { if (!hit && s && *s) hit = lower(s).find(match) != std::string::npos; };
                test(ref->GetName());
                test(base->GetName());
                test(Helpers::EditorId(base).c_str());
                test(Helpers::EditorId(ref).c_str());
                if (auto* m = base->As<RE::TESModel>()) test(m->GetModel());
                if (auto* f = Helpers::DefiningFile(ref)) test(f->GetFilename().data());
                if (auto* f = ref->GetFile(-1)) test(f->GetFilename().data());
                if (auto* f = Helpers::DefiningFile(base)) test(f->GetFilename().data());
                if (!hit) return kNext;
            }
            // counted after the filters, so the number answers "what did my question leave out"
            if (ref->IsDisabled() && !q.includeDisabled) { ++hiddenDisabled; return kNext; }

            Row r{ ref, ref->GetPosition().GetDistance(center), std::move(t), false, 0.0f, 0.0f, false, {} };
            // editor markers and model-less refs (triggers, idle and sound markers) keep a 3D node but nothing is drawn
            auto* tm = base->As<RE::TESModel>();
            const bool marker = ft == RE::FormType::IdleMarker || ((ft == RE::FormType::Static || ft == RE::FormType::Activator || ft == RE::FormType::Furniture) &&
                                                                      (base->GetFormFlags() & (1u << 23)));
            auto* root = ref->Get3D();
            r.drawn = root && !marker && !root->GetAppCulled() && (r.type == "actor" || !tm || (tm->GetModel() && *tm->GetModel()));
            if (r.drawn) {
                RE::NiPoint3 aim = root->world.translate;
                if (auto* b = base->As<RE::TESBoundObject>(); !b || b->boundData.boundMax.x <= b->boundData.boundMin.x) {
                    if (root->worldBound.radius > 0.0f) aim = root->worldBound.center;  // no usable OBND; the origin is often underground
                } else {
                    const auto& bd = b->boundData;
                    const RE::NiPoint3 mid{ (bd.boundMin.x + bd.boundMax.x) * 0.5f, (bd.boundMin.y + bd.boundMax.y) * 0.5f,
                                            (bd.boundMin.z + bd.boundMax.z) * 0.5f };
                    aim = root->world.translate + root->world.rotate * (mid * root->world.scale);
                }
                r.aim = aim;
                r.onScreen = project(aim, r.sx, r.sy);
            }
            if (q.onScreen && !r.onScreen) return kNext;
            rows.push_back(std::move(r));
            return kNext;
        };
        auto walk = [&](RE::TESObjectCELL* cell, bool needAttached) {
            if (cell && Helpers::FormReadable(cell) && (!needAttached || cell->IsAttached()))
                cell->ForEachReferenceInRange(center, q.radius, visit);
        };
        // the same cells LookAt walks (never TES::ForEachReferenceInRange: it crashed in GetSkyCell, see NPCManager.cpp)
        if (auto* in = tes->interiorCell; in && Helpers::FormReadable(in)) {
            walk(in, false);
        } else {
            if (auto* grid = tes->gridCells) {
                for (std::uint32_t x = 0; x < grid->length; ++x)
                    for (std::uint32_t y = 0; y < grid->length; ++y) walk(grid->GetCell(x, y), true);
            }
            if (auto* ws = tes->worldSpace; ws && Helpers::FormReadable(ws)) walk(ws->persistentCell, false);
        }
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
            return a.dist != b.dist ? a.dist < b.dist : a.ref->GetFormID() < b.ref->GetFormID();
        });

        auto hex = [](const RE::TESForm* f) { return std::format("{:08X}", f->GetFormID()); };
        auto r1 = [](float v) { return std::round(static_cast<double>(v) * 10.0) / 10.0; };
        auto r3 = [](float v) { return std::round(static_cast<double>(v) * 1000.0) / 1000.0; };
        json objects = json::array();

        if (q.group) {
            struct G { const Row* first; std::size_t n; };
            std::unordered_map<RE::FormID, G> by;
            std::vector<RE::FormID> order;
            for (const auto& r : rows) {
                auto [it, fresh] = by.try_emplace(r.ref->GetBaseObject()->GetFormID(), G{ &r, 0 });
                if (fresh) order.push_back(it->first);
                ++it->second.n;
            }
            for (auto id : order) {
                const auto& g = by.at(id);
                auto* base = g.first->ref->GetBaseObject();
                json o = {{"baseId", hex(base)}, {"type", g.first->type}, {"count", g.n},
                          {"nearestRefId", hex(g.first->ref)}, {"nearest", r1(g.first->dist)}};
                if (auto e = Helpers::EditorId(base); !e.empty()) o["editorId"] = std::move(e);
                if (const char* n = base->GetName(); n && *n) o["name"] = Helpers::Utf8(n);
                if (auto* m = base->As<RE::TESModel>(); m && m->GetModel() && *m->GetModel()) o["model"] = Helpers::Utf8(m->GetModel());
                objects.push_back(std::move(o));
            }
            return {{"count", objects.size()}, {"references", rows.size()}, {"scanned", scanned},
                    {"disabledLeftOut", hiddenDisabled}, {"objects", std::move(objects)}};
        }

        // what stands between the camera and the object's centre, from one line-of-sight ray through the collision world;
        // null when the ray gets there or hits the object itself. One point only: an object can peek out around a blocker.
        auto* world = player->GetParentCell()->GetbhkWorld();
        std::uint32_t filter = 0;
        player->GetCollisionFilterInfo(filter);
        filter = (filter & 0xFFFF0000u) | static_cast<std::uint32_t>(RE::COL_LAYER::kLOS);
        auto blocker = [&](const Row& row) -> json {
            if (!world || !camera) return nullptr;
            const float k = RE::bhkWorld::GetWorldScale();
            const auto& o = camera->world.translate;
            RE::bhkPickData pick;
            pick.rayInput.from.quad = _mm_setr_ps(o.x * k, o.y * k, o.z * k, 0.0f);
            pick.rayInput.to.quad = _mm_setr_ps(row.aim.x * k, row.aim.y * k, row.aim.z * k, 0.0f);
            pick.rayInput.filterInfo = filter;
            RE::BSReadLockGuard lock(world->worldLock);
            if (!world->PickObject(pick) || !pick.rayOutput.HasHit()) return nullptr;
            auto* hit = RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable);
            if (hit == row.ref) return nullptr;
            return hit ? json(hex(hit)) : json("landscape or unknown");
        };

        std::size_t unreadable = 0, blocked = 0;
        for (const auto& row : rows) {
            auto& ref = *row.ref;
            auto* base = ref.GetBaseObject();
            try {
                json o;
                o["refId"] = hex(&ref);
                o["baseId"] = hex(base);
                const char* nm = ref.GetName();
                if (!nm || !*nm) nm = base->GetName();
                o["name"] = Helpers::Utf8(nm);
                o["type"] = row.type;
                if (auto e = Helpers::EditorId(base); !e.empty()) o["editorId"] = std::move(e);
                o["distance"] = r1(row.dist);
                if (row.onScreen) {
                    o["screen"] = {r3(row.sx), r3(row.sy)};
                    if (json b = blocker(row); !b.is_null()) {
                        if (q.unblocked) { ++blocked; continue; }
                        o["behind"] = std::move(b);
                    }
                }
                if (!row.drawn) o["notDrawn"] = true;
                if (ref.IsLocked()) o["isLocked"] = true;
                if (ref.IsDisabled()) o["disabled"] = true;
                // expansion #8: a crafting station is furniture with a workbench type
                if (auto* fu = base->As<RE::TESFurniture>()) {
                    static const char* kBench[] = {"none", "createObject", "smithingWeapon", "enchanting",
                                                   "enchantingExperiment", "alchemy", "alchemyExperiment", "smithingArmor"};
                    const auto bt = static_cast<unsigned>(fu->workBenchData.benchType.get());
                    if (bt > 0 && bt < 8) o["workbench"] = kBench[bt];
                }
                if (row.type == "door") {
                    if (json t = DoorLink(ref); !t.is_null()) o["teleport"] = std::move(t);
                }
                if (q.detail) {
                    if (!ref.Get3D()) o["no3D"] = true;
                    // a model swap is what is drawn, so it is reported apart from the base's own model
                    if (auto* m = base->As<RE::TESModel>(); m && m->GetModel() && *m->GetModel()) o["model"] = Helpers::Utf8(m->GetModel());
                    if (auto* sw = ref.extraList.GetByType<RE::ExtraModelSwap>(); sw && sw->modelSwap && sw->modelSwap->GetModel())
                        o["modelSwap"] = Helpers::Utf8(sw->modelSwap->GetModel());
                    if (auto* f = Helpers::DefiningFile(&ref)) o["definedIn"] = Helpers::Utf8(f->GetFilename().data());
                    if (auto* f = ref.GetFile(-1)) o["lastChangedBy"] = Helpers::Utf8(f->GetFilename().data());
                    if (auto* f = Helpers::DefiningFile(base)) o["baseDefinedIn"] = Helpers::Utf8(f->GetFilename().data());
                    if (auto* f = base->GetFile(-1)) o["baseLastChangedBy"] = Helpers::Utf8(f->GetFilename().data());
                    const auto p = ref.GetPosition();
                    const auto a = ref.GetAngle();
                    constexpr float kDeg = 57.29578f;
                    o["pos"] = {r1(p.x), r1(p.y), r1(p.z)};
                    o["rotDeg"] = {r1(a.x * kDeg), r1(a.y * kDeg), r1(a.z * kDeg)};
                    if (auto* root = ref.Get3D()) o["scale"] = r3(root->world.scale);
                    if (auto* c = ref.GetParentCell()) o["cellId"] = hex(c);
                    if (auto* own = ref.GetOwner()) {
                        o["owner"] = hex(own);
                        if (const char* on = own->GetName(); on && *on) o["ownerName"] = Helpers::Utf8(on);
                    }
                    if (auto* ep = ref.extraList.GetByType<RE::ExtraEnableStateParent>()) {
                        if (auto par = ep->parent.get()) {
                            o["enableParent"] = hex(par.get());
                            o["enableParentDisabled"] = par->IsDisabled();
                        }
                    }
                    if (auto* lr = ref.extraList.GetByType<RE::ExtraLinkedRef>()) {
                        json links = json::array();
                        for (auto& l : lr->linkedRefs) {
                            if (!l.refr) continue;
                            json e = {{"refId", hex(l.refr)}};
                            if (l.keyword) {
                                const char* k = l.keyword->GetFormEditorID();
                                e["keyword"] = k && *k ? std::string(k) : hex(l.keyword);
                            }
                            links.push_back(std::move(e));
                        }
                        if (!links.empty()) o["linkedRefs"] = std::move(links);
                    }
                }
                objects.push_back(std::move(o));
            } catch (...) { ++unreadable; }
        }
        json out = {{"count", objects.size()}, {"scanned", scanned}, {"disabledLeftOut", hiddenDisabled}};
        if (unreadable) out["unreadable"] = unreadable;
        if (q.unblocked) out["blockedLeftOut"] = blocked;
        out["objects"] = std::move(objects);
        return out;
    }

    json UnlockDoor(const std::string& refFormIdHex) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(refFormIdHex));
            if (!form) return {{"error", "Reference not found: " + refFormIdHex}};

            auto* ref = form->As<RE::TESObjectREFR>();
            if (!ref) return {{"error", "Not a reference: " + refFormIdHex}};

            auto* lock = ref->GetLock();
            if (!lock) return {{"error", "Object has no lock"}};
            if (!lock->IsLocked()) return {{"error", "Already unlocked"}};

            lock->SetLocked(false);
            return {{"unlocked", true}, {"refId", refFormIdHex}, {"name", ref->GetName() ? ref->GetName() : ""}};
        } catch (...) {
            return {{"error", "Failed to unlock: " + refFormIdHex}};
        }
    }

    json LockDoor(const std::string& refFormIdHex, int lockLevel) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(refFormIdHex));
            if (!form) return {{"error", "Reference not found: " + refFormIdHex}};

            auto* ref = form->As<RE::TESObjectREFR>();
            if (!ref) return {{"error", "Not a reference: " + refFormIdHex}};

            auto* lock = ref->GetLock();
            if (!lock) return {{"error", "Object has no lock"}};

            lock->SetLocked(true);
            lock->baseLevel = static_cast<std::int8_t>(lockLevel);
            return {{"locked", true}, {"refId", refFormIdHex}, {"lockLevel", lockLevel}};
        } catch (...) {
            return {{"error", "Failed to lock: " + refFormIdHex}};
        }
    }

    json GetContainerInventory(const std::string& refFormIdHex) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(refFormIdHex));
            if (!form) return {{"error", "Reference not found: " + refFormIdHex}};

            auto* ref = form->As<RE::TESObjectREFR>();
            if (!ref) return {{"error", "Not a reference: " + refFormIdHex}};

            auto inv = ref->GetInventory();
            json items = json::array();

            for (auto& [itemForm, data] : inv) {
                if (!itemForm || data.first <= 0) continue;
                try {
                    // a copy with its own enchantment or tempering is worth more than its base: one row each
                    auto plain = data.first;
                    if (data.second && data.second->extraLists)
                        for (auto* x : *data.second->extraLists) {
                            if (!x || !(x->HasType(RE::ExtraDataType::kEnchantment) || x->HasType(RE::ExtraDataType::kHealth))) continue;
                            const auto n = std::min<std::int32_t>(std::max<std::int32_t>(x->GetCount(), 1), plain);
                            if (n <= 0) break;
                            RE::InventoryEntryData own(itemForm, n);
                            own.AddExtraList(x);
                            // not GetDisplayName(): it adds a text record to the game's own list for a tempered item
                            const auto* text = x->GetByType<RE::ExtraTextDisplayData>();
                            const char* nm = text ? text->displayName.c_str() : nullptr;
                            items.push_back({{"formId", std::format("{:08X}", itemForm->GetFormID())}, {"name", Helpers::Utf8(nm && *nm ? nm : itemForm->GetName())},
                                             {"count", n}, {"weight", itemForm->GetWeight()}, {"value", own.GetValue()}, {"customized", true}});
                            plain -= n;
                        }
                    if (plain <= 0) continue;
                    json item;
                    item["formId"] = std::format("{:08X}", itemForm->GetFormID());
                    item["name"] = itemForm->GetName();
                    item["count"] = plain;

                    if (auto* boundObj = itemForm->As<RE::TESBoundObject>()) {
                        item["weight"] = boundObj->GetWeight();
                        item["value"] = boundObj->GetGoldValue();
                    }
                    items.push_back(item);
                } catch (...) { continue; }
            }

            return {{"refId", refFormIdHex}, {"name", ref->GetName() ? ref->GetName() : ""},
                    {"isLocked", ref->IsLocked()}, {"items", items}, {"count", items.size()}};
        } catch (...) {
            return {{"error", "Failed to read container: " + refFormIdHex}};
        }
    }

    json DiscoverAllMapMarkers() {
        // tmm 1 is kept as console command — native approach requires iterating all
        // TESObjectREFR in every worldspace to find ExtraMapMarker data, which is
        // significantly more expensive than the engine's built-in tmm command.
        Helpers::ExecuteConsoleCommand("tmm 1");
        return {{"discovered", true}, {"message", "All map markers discovered"}};
    }

    json GetGameTime() {
        auto* calendar = RE::Calendar::GetSingleton();
        if (!calendar) return {{"error", "Calendar not available"}};

        json result;
        result["gameHour"] = calendar->GetHour();
        result["daysPassed"] = calendar->GetDaysPassed();
        result["day"] = calendar->GetDay();
        result["month"] = calendar->GetMonth();
        result["year"] = calendar->GetYear();
        result["dayOfWeek"] = calendar->GetDayOfWeek();
        return result;
    }

    json SetGameTime(float hours) {
        auto* calendar = RE::Calendar::GetSingleton();
        if (!calendar) return {{"error", "Calendar not available"}};

        // gameHour is a TESGlobal — set its value directly
        if (calendar->gameHour) {
            calendar->gameHour->value = hours;
            return {{"set", true}, {"gameHour", hours}};
        }
        return {{"error", "Game hour global not available"}};
    }

    json ToggleCollision(const std::string& refFormIdHex) {
        RE::TESObjectREFR* target = nullptr;

        if (refFormIdHex.empty() || refFormIdHex == "player") {
            target = RE::PlayerCharacter::GetSingleton();
        } else {
            try {
                auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(refFormIdHex));
                if (form) target = form->As<RE::TESObjectREFR>();
            } catch (...) {}
        }

        if (!target) return {{"error", "Target not found"}};

        // operator[] inserted `false` BEFORE the find below, so the "assume enabled"
        // branch never ran and the FIRST toggle reported "Collision On" while changing nothing (the second call then
        // left the player in no-clip). Look up first, insert the assumed-enabled state, then flip.
        auto formId = target->GetFormID();
        auto it = g_collisionState.find(formId);
        if (it == g_collisionState.end()) it = g_collisionState.emplace(formId, true).first;
        bool& enabled = it->second;
        enabled = !enabled;
        target->SetCollision(enabled);

        return {{"collisionEnabled", enabled},
                {"target", target->GetName() ? target->GetName() : ""},
                {"refId", std::format("{:08X}", formId)}};
    }

    // ==================== Economy (Phase 7) ====================

    json GetNearbyMerchants(float radius) {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};

        auto* processLists = RE::ProcessLists::GetSingleton();
        if (!processLists) return {{"error", "Process lists not available"}};

        auto playerPos = player->GetPosition();
        json merchants = json::array();

        for (auto& actorHandle : processLists->highActorHandles) {
            auto actorPtr = actorHandle.get();
            if (!actorPtr) continue;

            auto* actor = actorPtr.get();
            if (!actor || actor == player || actor->IsDead()) continue;

            auto actorPos = actor->GetPosition();
            float dx = actorPos.x - playerPos.x;
            float dy = actorPos.y - playerPos.y;
            float dz = actorPos.z - playerPos.z;
            float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (distance > radius) continue;

            // Check if this actor is a merchant via their factions
            bool isMerchant = false;
            std::string merchantType;

            actor->VisitFactions([&](RE::TESFaction* faction, std::int8_t) -> bool {
                if (faction && faction->IsVendor()) {
                    isMerchant = true;
                    merchantType = faction->GetName() ? faction->GetName() : "";
                }
                return true;
            });

            if (!isMerchant) continue;

            auto* base = actor->GetActorBase();
            json m;
            m["refId"] = std::format("{:08X}", actor->GetFormID());
            m["baseId"] = base ? std::format("{:08X}", base->GetFormID()) : "";
            m["name"] = actor->GetName();
            m["merchantFaction"] = merchantType;
            m["distance"] = distance;

            merchants.push_back(m);
        }

        return {{"merchants", merchants}, {"count", merchants.size()}};
    }

    json GetMerchantInventory(const std::string& refFormIdHex) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(refFormIdHex));
            if (!form) return {{"error", "Reference not found: " + refFormIdHex}};

            auto* actor = form->As<RE::Actor>();
            if (!actor) return {{"error", "Not an actor: " + refFormIdHex}};

            // Get the merchant's inventory (what they carry for sale)
            auto inv = actor->GetInventory();
            json items = json::array();

            for (auto& [itemForm, data] : inv) {
                if (!itemForm || data.first <= 0) continue;
                try {
                    json item;
                    item["formId"] = std::format("{:08X}", itemForm->GetFormID());
                    item["name"] = itemForm->GetName();
                    item["count"] = data.first;

                    if (auto* boundObj = itemForm->As<RE::TESBoundObject>()) {
                        item["value"] = boundObj->GetGoldValue();
                        item["weight"] = boundObj->GetWeight();
                    }

                    switch (itemForm->GetFormType()) {
                        case RE::FormType::Weapon: item["type"] = "weapon"; break;
                        case RE::FormType::Armor: item["type"] = "armor"; break;
                        case RE::FormType::AlchemyItem: item["type"] = "potion"; break;
                        case RE::FormType::Ingredient: item["type"] = "ingredient"; break;
                        case RE::FormType::Book: item["type"] = "book"; break;
                        case RE::FormType::Misc: item["type"] = "misc"; break;
                        default: item["type"] = "other"; break;
                    }

                    items.push_back(item);
                } catch (...) { continue; }
            }

            // expansion #3: what a vendor SELLS lives in the merchant chest of its vendor faction
            // (FACTION_VENDOR_DATA.merchantContainer, VENC), not on the actor; `items` above is the actor's own pack.
            json vendors = json::array();
            actor->VisitFactions([&](RE::TESFaction* faction, std::int8_t) -> bool {
                if (!faction || !faction->IsVendor()) return false;
                json v = {{"factionId", std::format("{:08X}", faction->GetFormID())},
                          {"faction", faction->GetName() ? Helpers::Utf8(faction->GetName()) : ""}};
                if (auto* file = faction->GetFile(0)) v["factionPlugin"] = std::string(file->GetFilename());
                auto* chest = faction->vendorData.merchantContainer;
                if (!chest) {
                    v["chest"] = nullptr;
                    v["problem"] = "NO_CHEST";
                } else {
                    v["chest"] = std::format("{:08X}", chest->GetFormID());
                    v["chestDisabled"] = chest->IsDisabled();
                    json ci = json::array();
                    std::int64_t total = 0;
                    for (auto& [f, d] : chest->GetInventory()) {
                        if (!f || d.first <= 0) continue;
                        total += d.first;
                        if (ci.size() < 200) ci.push_back({{"formId", std::format("{:08X}", f->GetFormID())}, {"count", d.first}});
                    }
                    v["chestItems"] = ci;
                    v["chestDistinct"] = ci.size();
                    v["chestTotal"] = total;
                    if (ci.empty()) v["problem"] = "EMPTY_CHEST";
                }
                vendors.push_back(v);
                return false;
            });
            return {{"refId", refFormIdHex},
                    {"name", actor->GetName() ? actor->GetName() : ""},
                    {"items", items}, {"count", items.size()}, {"vendors", vendors}};
        } catch (...) {
            return {{"error", "Failed to get merchant inventory: " + refFormIdHex}};
        }
    }

    json GetBounties() {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};

        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) return {{"error", "Data handler not available"}};

        json bounties = json::array();

        for (auto* faction : dataHandler->GetFormArray<RE::TESFaction>()) {
            if (!faction) continue;
            try {
                auto gold = player->GetCrimeGoldValue(faction);
                if (gold > 0) {
                    json b;
                    b["faction"] = faction->GetName() ? faction->GetName() : "";
                    b["factionFormId"] = std::format("{:08X}", faction->GetFormID());
                    b["bounty"] = gold;
                    bounties.push_back(b);
                }
            } catch (...) { continue; }
        }

        return {{"bounties", bounties}, {"totalBounties", bounties.size()}};
    }

    json ClearBounty(const std::string& factionFormIdHex) {
        try {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return {{"error", "Player not available"}};

            auto* faction = RE::TESForm::LookupByID<RE::TESFaction>(Helpers::ParseFormId(factionFormIdHex));
            if (!faction) return {{"error", "Faction not found: " + factionFormIdHex}};

            auto oldBounty = player->GetCrimeGoldValue(faction);
            player->SetCrimeGoldValue(faction, false, 0);
            player->SetCrimeGoldValue(faction, true, 0);

            return {{"cleared", true},
                    {"faction", faction->GetName() ? faction->GetName() : ""},
                    {"oldBounty", oldBounty}};
        } catch (...) {
            return {{"error", "Failed to clear bounty: " + factionFormIdHex}};
        }
    }

    json PlayMusic(const std::string& formIdHex) {
        try {
            auto* musicType = RE::TESForm::LookupByID<RE::BGSMusicType>(Helpers::ParseFormId(formIdHex));
            if (!musicType) return {{"error", "Music type not found: " + formIdHex}};

            auto* musicManager = RE::BSMusicManager::GetSingleton();
            if (!musicManager) return {{"error", "Music manager not available"}};

            musicType->DoPlay();

            return {
                {"playing", true},
                {"formId", formIdHex},
                {"name", musicType->GetFormEditorID() ? musicType->GetFormEditorID() : ""},
                {"priority", musicType->priority},
                {"fadeTime", musicType->fadeTime}
            };
        } catch (...) {
            return {{"error", "Failed to play music: " + formIdHex}};
        }
    }

    json StopMusic() {
        auto* musicManager = RE::BSMusicManager::GetSingleton();
        if (!musicManager) return {{"error", "Music manager not available"}};

        auto* current = musicManager->current;
        if (!current) return {{"stopped", false}, {"message", "No music currently playing"}};

        // BGSMusicType inherits from both TESForm and BSIMusicType.
        // dynamic_cast fails across the MI boundary. Use reinterpret offset instead:
        // BGSMusicType layout: TESForm (0x00-0x1F) + BSIMusicType (0x20-0x6F) + editorID (0x70)
        // BSIMusicType* points to offset 0x20, so BGSMusicType* = BSIMusicType* - 0x20
        std::string name;
        auto* bgsMusicType = reinterpret_cast<RE::BGSMusicType*>(
            reinterpret_cast<std::uintptr_t>(current) - 0x20);
        // Validate by checking if it's actually a MusicType form
        if (bgsMusicType && bgsMusicType->GetFormType() == RE::FormType::MusicType) {
            name = bgsMusicType->GetFormEditorID() ? bgsMusicType->GetFormEditorID() : "";
        }

        current->DoFinish(true);

        json result;
        result["stopped"] = true;
        result["wasPlaying"] = name;
        return result;
    }

    // ==================== Reference control + finders ====================
    // Native replacements for console paths that turned out dead through Conduit: `prid X` + `disable`
    // left getdisabled at 0, `<ref>.<cmd>` dot syntax fails, and GetBaseObject is not a console command.

    static RE::TESObjectREFR* LookupRef(const std::string& hex) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(hex));
            return form ? form->As<RE::TESObjectREFR>() : nullptr;
        } catch (...) {
            return nullptr;
        }
    }

    static json Files(const RE::TESForm* form) {
        json files = json::array();
        if (form && form->sourceFiles.array) {
            for (auto* f : *form->sourceFiles.array) {
                if (f) files.push_back(std::string(f->GetFilename()));
            }
        }
        return files;
    }

    static json RefState(RE::TESObjectREFR* ref) {
        json r;
        r["refId"] = std::format("{:08X}", ref->GetFormID());
        r["name"] = ref->GetName() ? ref->GetName() : "";
        r["disabled"] = ref->IsDisabled();
        r["deleted"] = ref->IsDeleted();
        auto* base = ref->GetBaseObject();
        r["baseId"] = base ? std::format("{:08X}", base->GetFormID()) : "";
        r["baseType"] = base ? std::string(RE::FormTypeToString(base->GetFormType())) : "";
        r["baseEditorId"] = Helpers::EditorId(base);
        r["baseFiles"] = Files(base);
        r["refFiles"] = Files(ref);
        if (auto* cell = ref->GetParentCell()) {
            r["cellId"] = std::format("{:08X}", cell->GetFormID());
            const char* ed = cell->GetFormEditorID();
            r["cellEditorId"] = ed ? ed : "";
            r["cellInterior"] = cell->IsInteriorCell();
        }
        const auto pos = ref->GetPosition();
        r["pos"] = {pos.x, pos.y, pos.z};
        return r;
    }

    json GetRefState(const std::string& refFormIdHex) {
        auto* ref = LookupRef(refFormIdHex);
        if (!ref) return {{"error", "Reference not found: " + refFormIdHex}};
        return RefState(ref);
    }

    // quests an actor fills an alias in (disabling one can dispel alias spells while the alias stays filled)
    static json AliasQuests(RE::TESObjectREFR* ref) {
        json qs = json::array();
        auto* xa = ref->extraList.GetByType<RE::ExtraAliasInstanceArray>();
        if (!xa) return qs;
        RE::BSReadLockGuard guard{ xa->lock };
        for (auto* inst : xa->aliases) {
            if (inst && inst->quest) {
                const char* ed = inst->quest->GetFormEditorID();
                qs.push_back(std::format("{:08X} {}", inst->quest->GetFormID(), ed ? ed : ""));
            }
        }
        return qs;
    }

    json SetRefEnabled(const std::string& refFormIdHex, bool enable, bool force) {
        auto* ref = LookupRef(refFormIdHex);
        if (!ref) return {{"error", "Reference not found: " + refFormIdHex}};
        if (ref->IsPlayerRef()) return {{"error", "Refusing to disable / enable the player"}};
        // the native call skips an unchanged state, which used to be reported as a completed action
        if (enable == !ref->IsDisabled()) {
            json r = RefState(ref);
            r["error"] = enable ? "Reference is already enabled; nothing changed" : "Reference is already disabled; nothing changed";
            return r;
        }
        // Enable on a deleted ref clears the disabled flag but leaves it deleted
        if (enable && ref->IsDeleted()) return {{"error", "Reference is deleted; enabling it would not bring it back"}};
        auto* actor = ref->As<RE::Actor>();
        const json aliases = AliasQuests(ref);
        if (actor && !aliases.empty() && !force) {
            return {{"error", "Actor fills quest aliases; disabling or enabling it can dispel alias spells and reset its AI. "
                              "Pass force=true to proceed"}, {"aliasQuests", aliases}};
        }
        if (enable) ref->Enable(false);
        else ref->Disable();
        json r = RefState(ref);
        r["action"] = enable ? "enable" : "disable";
        if (actor) {
            r["aliasQuests"] = aliases;
            r["note"] = "Actor: disable clears its AI process and can dispel actor / worn / alias effects; enable builds a "
                        "new process and does not restore the previous package, combat state or effects";
        }
        return r;
    }

    json DeleteRef(const std::string& refFormIdHex) {
        auto* ref = LookupRef(refFormIdHex);
        if (!ref) return {{"error", "Reference not found: " + refFormIdHex}};
        if (ref->IsPlayerRef()) return {{"error", "Refusing to delete the player"}};
        // only refs created at runtime (FF ids, e.g. placeatme): deleting a plugin-placed ref changes the save
        if ((ref->GetFormID() >> 24) != 0xFF) return {{"error", "Only runtime (FF) references can be deleted; use disable_ref"}};
        if (ref->IsDeleted()) return {{"error", "Reference is already deleted; nothing changed"}};
        // Disable the ref, then queue Papyrus ObjectReference.Delete on it through the VM rather than only setting the
        // deleted flag (we are on the game thread, so the call is queued, not awaited). The empty argument provider
        // stays owned by this function (unique_ptr).
        auto* vm = RE::SkyrimVM::GetSingleton();
        auto* policy = vm && vm->impl ? vm->impl->GetObjectHandlePolicy() : nullptr;
        if (!policy) return {{"error", "Papyrus VM not available"}};
        const auto handle = policy->GetHandleForObject(ref->GetFormType(), ref);
        if (handle == policy->EmptyHandle()) return {{"error", "No VM handle for the reference"}};
        ref->Disable();
        std::unique_ptr<RE::BSScript::IFunctionArguments> noArgs{ RE::MakeFunctionArguments() };
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> noCallback;
        const bool queued = vm->impl->DispatchMethodCall(handle, RE::BSFixedString("ObjectReference"),
                                                         RE::BSFixedString("Delete"), noArgs.get(), noCallback);
        json r = RefState(ref);
        r["action"] = "delete";
        r["deleteQueued"] = queued;
        r["persistent"] = ref->IsPersistent();
        r["note"] = std::string("ObjectReference.Delete was queued on the VM; read get_ref_state for the deleted flag.") +
                    (ref->IsPersistent() ? " The ref is persistent; get_ref_state shows what the game did with it." : "");
        if (!queued) {
            // A ref with no script attached may have no bound VM object, so the dispatch can fail (placeatme and marker
            // refs). Fall back to the engine's deleted flag: the ref is disabled and flagged instead.
            // Flagging a loaded actor this way crashed the game while it was still simulated, so only refs with no 3D
            // and no AI (markers, unloaded objects) are flagged; a loaded actor or a ref with 3D stays disabled only.
            if (ref->GetFormType() == RE::FormType::ActorCharacter || ref->Get3D()) {
                r["deleteFlagged"] = false;
                r["note"] = "No VM object for this ref (no scripts attached), and it is a loaded actor or has 3D: left "
                            "DISABLED only, because the engine flag frees a live actor and crashes the game.";
            } else {
                ref->SetDelete(true);
                r["deleteFlagged"] = true;
                r["note"] = "No VM object for this ref (no scripts attached): disabled and flagged deleted via the engine flag.";
            }
        }
        return r;
    }

    static std::string Lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    static bool AllTerms(const std::string& hay, const std::vector<std::string>& terms) {
        for (const auto& t : terms) {
            if (hay.find(t) == std::string::npos) return false;
        }
        return true;
    }

    static std::vector<std::string> Terms(const std::string& q) {
        std::vector<std::string> out;
        std::string cur;
        for (char c : Lower(q)) {
            if (c == ' ') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
            else cur += c;
        }
        if (!cur.empty()) out.push_back(cur);
        return out;
    }

    // substring / all-words search over EVERY EditorID the engine keeps (hundreds of thousands with
    // powerofthree's Tweaks), optionally one record type ("CELL", "REFR", "STAT", ...). find_cell is this with CELL.
    json FindForms(const std::string& query, const std::string& typeFilter, int limit) {
        const auto terms = Terms(query);
        if (terms.empty()) return {{"error", "Empty query"}};
        const std::string want = Lower(typeFilter);
        json hits = json::array();
        int total = 0;
        const auto& [map, lock] = RE::TESForm::GetAllFormsByEditorID();
        RE::BSReadLockGuard guard{ lock };
        if (!map) return {{"error", "Editor-ID map not available"}};
        char nbuf[512];
        for (auto& [ed, form] : *map) {
            if (!Helpers::FormReadable(form)) continue;     // a freed / deleted form in the map
            const std::string type(RE::FormTypeToString(form->GetFormType()));
            if (!want.empty() && Lower(type) != want) continue;
            const std::string edid = ed.c_str() ? ed.c_str() : "";
            if (!Helpers::SafeFormName(form, nbuf, sizeof(nbuf))) continue;
            const std::string name = nbuf;
            if (!AllTerms(Lower(edid + " " + name), terms)) continue;
            ++total;
            if (static_cast<int>(hits.size()) < limit) {
                json h = {{"editorId", edid}, {"name", name}, {"type", type},
                          {"formId", std::format("{:08X}", form->GetFormID())}};
                if (auto* cell = form->As<RE::TESObjectCELL>()) {
                    h["interior"] = cell->IsInteriorCell();
                    h["teleport"] = edid;
                }
                hits.push_back(h);
            }
        }
        return {{"query", query}, {"type", typeFilter}, {"forms", hits}, {"count", hits.size()}, {"totalMatches", total}};
    }

    json FindCell(const std::string& query, int limit) { return FindForms(query, "CELL", limit); }

    static RE::TESObjectREFR* FindMapMarker(const std::string& query, std::string& foundName) {
        const auto terms = Terms(query);
        if (terms.empty()) return nullptr;
        // "dragonbridge" finds "Dragon Bridge": a name also matches with its spaces out
        const auto joined = [](std::string s) { std::erase(s, ' '); return Lower(s); };
        const std::string wanted = joined(query);
        RE::TESObjectREFR* best = nullptr;
        const auto& [map, lock] = RE::TESForm::GetAllForms();
        RE::BSReadLockGuard guard{ lock };
        if (!map) return nullptr;
        for (auto& [id, form] : *map) {
            if (!Helpers::FormReadable(form) || !form->Is(RE::FormType::Reference)) continue;
            auto* ref = form->As<RE::TESObjectREFR>();
            auto* xm = ref->extraList.GetByType<RE::ExtraMapMarker>();
            if (!xm || !xm->mapData) continue;
            const char* n = xm->mapData->locationName.GetFullName();
            const std::string name = n ? n : "";
            if (name.empty() || (!AllTerms(Lower(name), terms) && joined(name) != wanted)) continue;
            // prefer an exact name (any case, spaces or not) over a partial match
            const bool exact = joined(name) == wanted;
            if (!best || exact) { best = ref; foundName = name; }   // a later exact one may replace it
            if (Lower(name) == Lower(query)) break;   // the name as typed beats one that only matches without its spaces
        }
        return best;
    }

    // which nearby containers hold an item, in one call (the probe took 12)
    json FindItemInContainers(const std::string& itemHex, float radius, int limit) {
        RE::FormID item = 0;
        try { item = Helpers::ParseFormId(itemHex); } catch (...) { return {{"error", "item is not hex: " + itemHex}}; }
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* cell = player ? player->GetParentCell() : nullptr;
        if (!cell) return {{"error", "Cell not available"}};
        json hits = json::array();
        int scanned = 0;
        cell->ForEachReferenceInRange(player->GetPosition(), radius, [&](RE::TESObjectREFR* ref) -> RE::BSContainer::ForEachResult {
            if (!ref || ref == player) return RE::BSContainer::ForEachResult::kContinue;
            auto* base = ref->GetBaseObject();
            if (!base || !base->Is(RE::FormType::Container)) return RE::BSContainer::ForEachResult::kContinue;
            ++scanned;
            auto inv = ref->GetInventory([item](RE::TESBoundObject& o) { return o.GetFormID() == item; }, true);
            for (auto& [obj, data] : inv) {
                if (data.first > 0) {
                    hits.push_back({{"refId", std::format("{:08X}", ref->GetFormID())},
                                    {"name", ref->GetName() ? ref->GetName() : ""}, {"count", data.first},
                                    {"locked", ref->IsLocked()}});
                }
            }
            return static_cast<int>(hits.size()) >= limit ? RE::BSContainer::ForEachResult::kStop
                                                          : RE::BSContainer::ForEachResult::kContinue;
        });
        return {{"item", itemHex}, {"containers", hits}, {"count", hits.size()}, {"containersScanned", scanned},
                {"note", "inventories read without initialising (an unopened leveled container may list fewer)"}};
    }

    // AI package / process and named animation-graph variables of one actor
    json GetNpcAiState(const std::string& refFormIdHex, const json& graphVars) {
        auto* actor = Helpers::ResolveActor(refFormIdHex);
        if (!actor) return {{"error", "Actor not found: " + refFormIdHex}};
        json r;
        r["refId"] = std::format("{:08X}", actor->GetFormID());
        r["aiEnabled"] = actor->IsAIEnabled();
        r["inCombat"] = actor->IsInCombat();
        if (auto* pkg = actor->GetCurrentPackage()) {
            r["packageId"] = std::format("{:08X}", pkg->GetFormID());
            const char* ed = pkg->GetFormEditorID();
            r["packageEditorId"] = ed ? ed : "";
        } else {
            r["packageId"] = nullptr;
        }
        r["hasProcess"] = actor->GetActorRuntimeData().currentProcess != nullptr;
        // what the bug catcher's NPC rules need, all additive
        r["isDead"] = actor->IsDead();
        r["inRagdoll"] = actor->IsInRagdollState();
        r["onMount"] = actor->IsOnMount();   // kRidingMount shares kIsSitting's value
        if (auto* st = actor->AsActorState()) {
            r["sitSleepState"] = static_cast<int>(st->GetSitSleepState());
            const auto& s1 = st->actorState1;
            r["movingFlags"] = static_cast<bool>(s1.movingBack || s1.movingForward || s1.movingRight || s1.movingLeft);
        }
        if (auto furn = actor->GetOccupiedFurniture().get()) r["furnitureRefId"] = std::format("{:08X}", furn->GetFormID());
        else r["furnitureRefId"] = nullptr;
        r["combatTargetRefId"] = nullptr;
        if (auto tgt = actor->GetActorRuntimeData().currentCombatTarget.get()) {
            r["combatTargetRefId"] = std::format("{:08X}", tgt->GetFormID());
            r["combatTargetIsPlayer"] = tgt->IsPlayerRef();
            int shared = 0;
            if (auto* npc = actor->GetActorBase()) {
                for (const auto& fr : npc->factions)
                    if (fr.faction && fr.rank >= 0 && tgt->IsInFaction(fr.faction)) ++shared;
            }
            r["combatTargetSharedFactions"] = shared;
        }
        if (auto* pkg = actor->GetCurrentPackage()) {
            if (auto* file = pkg->GetFile(0)) r["packageFile"] = std::string(file->GetFilename());
            bool own = false;
            if (auto* npc = actor->GetActorBase())
                for (auto* p : npc->aiPackages.packages) if (p == pkg) { own = true; break; }
            r["packageInOwnList"] = own;
        }
        int aliasCount = 0;
        if (auto* xa = actor->extraList.GetByType<RE::ExtraAliasInstanceArray>()) {   // read under the lock
            RE::BSReadLockGuard g{ xa->lock };
            aliasCount = static_cast<int>(xa->aliases.size());
        }
        r["aliasCount"] = aliasCount;
        // the "busy" block. Every read here is a snapshot on the game thread; nothing
        // is changed (no scene end, no furniture eviction, no EvaluatePackage).
        {
            json busy;
            busy["scene"] = nullptr;
            if (auto* sc = actor->GetCurrentScene()) {
                busy["scene"] = {{"id", std::format("{:08X}", sc->GetFormID())},
                                 {"questId", sc->parentQuest ? json(std::format("{:08X}", sc->parentQuest->GetFormID())) : json(nullptr)},
                                 // expansion #5: an actor still attached to a scene that is not
                                 // playing is the stuck-scene state; the quest stage shows whether the scene's quest moved
                                 {"isPlaying", sc->isPlaying},
                                 {"phases", sc->phases.size()},
                                 {"questStage", sc->parentQuest ? json(sc->parentQuest->GetCurrentStageID()) : json(nullptr)}};
                if (auto* f = sc->GetFile(0)) busy["scene"]["plugin"] = std::string(f->GetFilename());
            }
            static const char* kSit[] = {"normal", "wantToSit", "waitingForSitAnim", "sitting", "wantToStand",
                                         "wantToSleep", "waitingForSleepAnim", "sleeping", "wantToWake"};
            int sit = -1;
            if (auto* st = actor->AsActorState()) sit = static_cast<int>(st->GetSitSleepState());
            busy["sitSleepState"] = (sit >= 0 && sit <= 8) ? json(kSit[sit]) : json(nullptr);
            busy["furnitureRefId"] = r["furnitureRefId"];
            busy["mounted"] = actor->IsOnMount();
            busy["playerTeammate"] = actor->IsPlayerTeammate();
            float wait = 0.0f;
            if (auto* avo = actor->AsActorValueOwner()) wait = avo->GetActorValue(RE::ActorValue::kWaitingForPlayer);
            busy["waitingForPlayer"] = wait;
            bool ad = false;   // explicit false and "not on this graph" must differ
            busy["animationDriven"] = actor->GetGraphVariableBool("bAnimationDriven", ad) ? json(ad) : json(nullptr);
            json pk;
            pk["slot"] = nullptr; pk["source"] = "unknown"; pk["ownerQuestId"] = nullptr;
            auto* proc = actor->GetActorRuntimeData().currentProcess;
            auto* pkg = actor->GetCurrentPackage();
            if (pkg && proc) {
                const bool runOnce = proc->middleHigh && proc->middleHigh->runOncePackage.package == pkg;
                pk["slot"] = runOnce ? "runOnce" : "current";
                if (pkg->ownerQuest) pk["ownerQuestId"] = std::format("{:08X}", pkg->ownerQuest->GetFormID());
                json cands = json::array();
                if (auto* npc = actor->GetActorBase())
                    for (auto* p : npc->aiPackages.packages) if (p == pkg) { cands.push_back({{"source", "base"}}); break; }
                if (auto* xa = actor->extraList.GetByType<RE::ExtraAliasInstanceArray>()) {
                    RE::BSReadLockGuard lk{ xa->lock };   // the engine's own walk takes this lock (B)
                    for (auto* inst : xa->aliases) {
                        if (!inst || !inst->instancedPackages) continue;
                        for (auto* p : *inst->instancedPackages)
                            if (p == pkg) {
                                cands.push_back({{"source", "questAlias"},
                                                 {"questId", inst->quest ? json(std::format("{:08X}", inst->quest->GetFormID())) : json(nullptr)},
                                                 {"aliasId", inst->alias ? json(inst->alias->aliasID) : json(nullptr)}});
                                break;
                            }
                    }
                }
                if (runOnce) pk["source"] = "override";
                else if (cands.size() == 1) pk["source"] = cands[0]["source"];
                else if (cands.size() > 1) pk["source"] = "ambiguous";
                if (!cands.empty()) pk["candidates"] = cands;
            }
            busy["package"] = pk;
            // movement warnings: every applicable reason, structured
            json warn = json::array();
            if (!busy["scene"].is_null()) warn.push_back("scene");
            if (sit > 0) warn.push_back("sitSleep");
            if (!busy["furnitureRefId"].is_null()) warn.push_back("furniture");
            if (busy["mounted"].get<bool>()) warn.push_back("mounted");
            if (wait != 0.0f) warn.push_back("waitingForPlayer");
            if (busy["animationDriven"].is_boolean() && busy["animationDriven"].get<bool>()) warn.push_back("animationDriven");
            if (actor->IsInCombat()) warn.push_back("combat");
            if (pk["slot"] == "runOnce") warn.push_back("runOnceOccupied");
            busy["warnings"] = warn;
            r["busy"] = busy;
        }
        json vars = json::object();
        if (graphVars.is_array()) {
            for (auto& g : graphVars) {
                if (!g.is_string()) continue;
                const RE::BSFixedString name(g.get<std::string>());
                bool b = false; std::int32_t i = 0; float f = 0.0f;
                if (actor->GetGraphVariableBool(name, b)) vars[g.get<std::string>()] = {{"bool", b}};
                else if (actor->GetGraphVariableInt(name, i)) vars[g.get<std::string>()] = {{"int", i}};
                else if (actor->GetGraphVariableFloat(name, f)) vars[g.get<std::string>()] = {{"float", f}};
                else vars[g.get<std::string>()] = nullptr;   // not on this graph
            }
        }
        r["graphVariables"] = vars;
        return r;
    }

    json MoveToNpc(const std::string& query) {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};
        // a hex id: an actor reference directly, or an NPC base whose reference we look for
        RE::TESForm* direct = nullptr;
        try { direct = RE::TESForm::LookupByID(Helpers::ParseFormId(query)); } catch (...) {}
        RE::TESNPC* base = nullptr;
        RE::Actor* target = nullptr;
        if (direct) {
            target = direct->As<RE::Actor>();
            base = direct->As<RE::TESNPC>();
        }
        const std::string want = Lower(query);
        json candidates = json::array();
        if (!target) {
            const auto& [map, lock] = RE::TESForm::GetAllForms();
            RE::BSReadLockGuard guard{ lock };
            if (!map) return {{"error", "Form map not available"}};
            for (auto& [id, form] : *map) {
                if (!Helpers::FormReadable(form) || !form->Is(RE::FormType::ActorCharacter)) continue;
                auto* a = form->As<RE::Actor>();
                if (!a || a->IsPlayerRef() || a->IsDeleted()) continue;
                auto* b = a->GetActorBase();
                bool match = base ? (b == base || a->GetBaseObject() == base)
                                  : (a->GetName() && Lower(a->GetName()) == want);
                if (!match) continue;
                if (candidates.size() < 10) {
                    candidates.push_back({{"refId", std::format("{:08X}", a->GetFormID())},
                                          {"disabled", a->IsDisabled()}, {"dead", a->IsDead()}});
                }
                // prefer an enabled, living, plugin-placed (not FF) reference
                const bool better = !target || (target->IsDisabled() && !a->IsDisabled()) ||
                                    ((target->GetFormID() >> 24) == 0xFF && (a->GetFormID() >> 24) != 0xFF);
                if (better) target = a;
            }
        }
        if (!target) return {{"error", "No actor reference found for: " + query}};
        // a direct id skipped the scan's filters, so the player (a no-op move reported as success) and a
        // deleted actor got through
        if (target->IsPlayerRef()) return {{"error", "Target is the player"}};
        if (target->IsDeleted()) return {{"error", "Target actor is deleted"}};
        // refuse a target that is not placed in the world
        if (!target->GetParentCell() && !target->GetWorldspace())
            return {{"error", "Target actor has no cell or worldspace (not placed in the world)"}};
        player->MoveTo(target);
        json r = RefState(target);
        // Conduit only requests the move here, so the response is not proof the player arrived; it says
        // to confirm with get_player_info
        r["moveQueued"] = true;
        r["note"] = "The player move is applied on a later frame; confirm with get_player_info";
        r["candidates"] = candidates;
        return r;
    }

    json GetTrackedCollision() {
        json out = json::object();
        for (auto& [id, on] : g_collisionState) out[std::format("{:08X}", id)] = on;
        return out;
    }

}
