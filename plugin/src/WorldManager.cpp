#include "WorldManager.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <format>
#include <unordered_map>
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
            if (auto* tasks = SKSE::GetTaskInterface()) {
                // the reply only acknowledges scheduling; the command's own error is logged here
                tasks->AddTask([cellId]() {
                    auto r = Helpers::ExecuteConsoleCommand("coc " + cellId);
                    if (r.contains("error")) SKSE::log::warn("deferred coc {} failed: {}", cellId, r["error"].dump());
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

    json PlaceAtPlayer(const std::string& baseIdHex, int count) {
        // Like the console's player.placeatme, but answers with the references it created, so a caller can act on exactly
        // what it spawned (the console form returns nothing). Takes any bound object, including a leveled
        // actor list, which the engine resolves at placement.
        RE::FormID id = 0;
        try { id = static_cast<RE::FormID>(std::stoul(baseIdHex, nullptr, 16)); } catch (...) {}
        auto* base = id ? RE::TESForm::LookupByID<RE::TESBoundObject>(id) : nullptr;
        if (!base) return {{"error", "'" + baseIdHex + "' is not a placeable base form"}};
        // direct creation does not resolve a leveled list (the console and Papyrus do), and spells are
        // bound objects too. Refuse both rather than place something other than what was asked.
        if (base->Is(RE::FormType::LeveledNPC) || base->Is(RE::FormType::LeveledItem) || base->Is(RE::FormType::LeveledSpell))
            return {{"error", "'" + baseIdHex + "' is a leveled list: pass one of its NPC / item entries instead"}};
        if (base->Is(RE::FormType::Spell) || base->Is(RE::FormType::Enchantment))   // scrolls/potions stay placeable
            return {{"error", "'" + baseIdHex + "' is a spell or enchantment, not something placeable"}};
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};
        count = std::clamp(count, 1, 10);
        json refs = json::array();
        for (int i = 0; i < count; ++i) {
            auto ref = player->PlaceObjectAtMe(base, false);
            if (!ref) continue;
            json r = {{"refId", std::format("{:08X}", ref->GetFormID())}};
            if (auto* b = ref->GetBaseObject()) r["baseId"] = std::format("{:08X}", b->GetFormID());
            if (const char* n = ref->GetName(); n && n[0]) r["name"] = Helpers::Utf8(n);
            refs.push_back(r);
        }
        return {{"placed", refs}, {"requested", count}, {"base", std::format("{:08X}", id)}};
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

    json GetNearbyObjects(float radius, const std::string& typeFilter) {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};

        auto* cell = player->GetParentCell();
        if (!cell) return {{"error", "Cell not available"}};

        auto playerPos = player->GetPosition();
        json objects = json::array();

        std::string lowerFilter = typeFilter;
        std::transform(lowerFilter.begin(), lowerFilter.end(), lowerFilter.begin(), ::tolower);

        cell->ForEachReferenceInRange(playerPos, radius, [&](RE::TESObjectREFR* refPtr) -> RE::BSContainer::ForEachResult {
            if (!refPtr || refPtr == player) return RE::BSContainer::ForEachResult::kContinue;
            auto& ref = *refPtr;

            try {
                auto* baseObj = ref.GetBaseObject();
                if (!baseObj) return RE::BSContainer::ForEachResult::kContinue;

                std::string typeStr;
                bool include = lowerFilter.empty() || lowerFilter == "all";

                switch (baseObj->GetFormType()) {
                    case RE::FormType::Container:
                        typeStr = "container";
                        if (lowerFilter == "container" || lowerFilter == "chest") include = true;
                        break;
                    case RE::FormType::Door:
                        typeStr = "door";
                        if (lowerFilter == "door") include = true;
                        break;
                    case RE::FormType::Furniture:
                        typeStr = "furniture";
                        if (lowerFilter == "furniture" || lowerFilter == "crafting") include = true;
                        break;
                    case RE::FormType::Activator:
                        typeStr = "activator";
                        if (lowerFilter == "activator") include = true;
                        break;
                    case RE::FormType::Flora:
                        typeStr = "flora";
                        if (lowerFilter == "flora" || lowerFilter == "plant") include = true;
                        break;
                    case RE::FormType::Light:
                        typeStr = "light";
                        if (lowerFilter == "light") include = true;
                        break;
                    case RE::FormType::Static:
                        typeStr = "static";
                        if (lowerFilter == "static") include = true;
                        break;
                    default:
                        if (ref.As<RE::Actor>()) return RE::BSContainer::ForEachResult::kContinue;
                        typeStr = "other";
                        break;
                }

                if (!include) return RE::BSContainer::ForEachResult::kContinue;

                auto refPos = ref.GetPosition();
                float dx = refPos.x - playerPos.x;
                float dy = refPos.y - playerPos.y;
                float dz = refPos.z - playerPos.z;
                float distance = std::sqrt(dx * dx + dy * dy + dz * dz);

                json obj;
                obj["refId"] = std::format("{:08X}", ref.GetFormID());
                obj["baseId"] = std::format("{:08X}", baseObj->GetFormID());
                obj["name"] = ref.GetName() ? ref.GetName() : (baseObj->GetName() ? baseObj->GetName() : "");
                obj["type"] = typeStr;
                obj["distance"] = distance;
                obj["isLocked"] = ref.IsLocked();

                objects.push_back(obj);
            } catch (...) {}

            return RE::BSContainer::ForEachResult::kContinue;
        });

        return {{"objects", objects}, {"count", objects.size()}};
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
                    json item;
                    item["formId"] = std::format("{:08X}", itemForm->GetFormID());
                    item["name"] = itemForm->GetName();
                    item["count"] = data.first;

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

            return {{"refId", refFormIdHex},
                    {"name", actor->GetName() ? actor->GetName() : ""},
                    {"items", items}, {"count", items.size()}};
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
            if (name.empty() || !AllTerms(Lower(name), terms)) continue;
            // prefer an exact (case-insensitive) name over a partial match
            if (!best || Lower(name) == Lower(query)) { best = ref; foundName = name; }
            if (Lower(name) == Lower(query)) break;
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
