#include "TaskQueue.h"
#include "NPCManager.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <unordered_set>
#include <unordered_map>
#include <chrono>
#include <atomic>
#include <thread>

#include <format>

namespace Conduit::NPCManager {

    using json = nlohmann::json;

    json GetNearbyNPCs(float radius) {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};

        auto playerPos = player->GetPosition();
        json npcs = json::array();

        auto* processLists = RE::ProcessLists::GetSingleton();
        if (!processLists) return {{"error", "Process lists not available"}};

        for (auto& actorHandle : processLists->highActorHandles) {
            auto actorPtr = actorHandle.get();
            if (!actorPtr) continue;

            auto* actor = actorPtr.get();
            if (!actor || actor == player) continue;

            auto actorPos = actor->GetPosition();
            float dx = actorPos.x - playerPos.x;
            float dy = actorPos.y - playerPos.y;
            float dz = actorPos.z - playerPos.z;
            float distance = std::sqrt(dx * dx + dy * dy + dz * dz);

            if (distance > radius) continue;

            auto* base = actor->GetActorBase();
            json npc;
            npc["refId"] = std::format("{:08X}", actor->GetFormID());
            npc["baseId"] = base ? std::format("{:08X}", base->GetFormID()) : "";
            npc["name"] = actor->GetName();
            npc["race"] = base && base->GetRace() ? base->GetRace()->GetName() : "unknown";
            npc["level"] = actor->GetLevel();
            npc["distance"] = distance;
            npc["isDead"] = actor->IsDead();
            npc["isEssential"] = actor->IsEssential();
            npc["isHostile"] = actor->IsHostileToActor(player);

            npcs.push_back(npc);
        }

        return {{"npcs", npcs}};
    }

    json GetActorInfo(const std::string& formIdHex) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(formIdHex));
            if (!form) return {{"error", "Form not found: " + formIdHex}};

            auto* actor = form->As<RE::Actor>();
            if (!actor) return {{"error", "Not an actor: " + formIdHex}};

            auto* base = actor->GetActorBase();
            auto pos = actor->GetPosition();
            auto* avo = actor->AsActorValueOwner();

            json result;
            result["formId"] = formIdHex;
            result["name"] = actor->GetName();
            result["race"] = base && base->GetRace() ? base->GetRace()->GetName() : "unknown";
            result["level"] = actor->GetLevel();
            result["isDead"] = actor->IsDead();
            result["isEssential"] = actor->IsEssential();
            result["isInCombat"] = actor->IsInCombat();
            result["posX"] = pos.x;
            result["posY"] = pos.y;
            result["posZ"] = pos.z;

            if (avo) {
                result["health"] = avo->GetActorValue(RE::ActorValue::kHealth);
                result["healthMax"] = Helpers::ActorValueMax(actor, RE::ActorValue::kHealth);
            }

            auto* cell = actor->GetParentCell();
            result["cellName"] = cell ? cell->GetName() : "unknown";

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (player) {
                result["isHostile"] = actor->IsHostileToActor(player);
            }

            return result;
        } catch (...) {
            return {{"error", "Invalid FormID: " + formIdHex}};
        }
    }

    json GetNPCDetailedInfo(const std::string& refFormIdHex) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(refFormIdHex));
            if (!form) return {{"error", "Reference not found: " + refFormIdHex}};

            auto* actor = form->As<RE::Actor>();
            if (!actor) return {{"error", "Not an actor: " + refFormIdHex}};

            auto* base = actor->GetActorBase();
            auto* avo = actor->AsActorValueOwner();
            auto pos = actor->GetPosition();

            json result;
            result["refId"] = refFormIdHex;
            result["baseId"] = base ? std::format("{:08X}", base->GetFormID()) : "";
            result["name"] = actor->GetName();

            // Basic info
            result["race"] = base && base->GetRace() ? base->GetRace()->GetName() : "unknown";
            result["sex"] = base ? (base->GetSex() == RE::SEX::kMale ? "male" : "female") : "unknown";
            result["level"] = actor->GetLevel();

            // Class
            if (base && base->npcClass) {
                result["class"] = base->npcClass->GetName();
                result["classFormId"] = std::format("{:08X}", base->npcClass->GetFormID());
            }

            // Combat style
            if (base && base->combatStyle) {
                result["combatStyle"] = base->combatStyle->GetName() ? base->combatStyle->GetName() : "";
                result["combatStyleFormId"] = std::format("{:08X}", base->combatStyle->GetFormID());
            }

            // Outfit
            if (base && base->defaultOutfit) {
                result["outfit"] = base->defaultOutfit->GetName() ? base->defaultOutfit->GetName() : "";
                result["outfitFormId"] = std::format("{:08X}", base->defaultOutfit->GetFormID());
            }

            // Stats
            if (avo) {
                result["health"] = avo->GetActorValue(RE::ActorValue::kHealth);
                result["healthMax"] = Helpers::ActorValueMax(actor, RE::ActorValue::kHealth);
                result["magicka"] = avo->GetActorValue(RE::ActorValue::kMagicka);
                result["stamina"] = avo->GetActorValue(RE::ActorValue::kStamina);
            }

            // State flags
            result["isDead"] = actor->IsDead();
            result["isEssential"] = actor->IsEssential();
            result["isProtected"] = actor->IsProtected();
            result["isGhost"] = actor->IsGhost();
            result["isChild"] = actor->IsChild();
            result["isPlayerTeammate"] = actor->IsPlayerTeammate();
            result["isCommandedActor"] = actor->IsCommandedActor();
            result["isInCombat"] = actor->IsInCombat();

            // Position
            result["posX"] = pos.x;
            result["posY"] = pos.y;
            result["posZ"] = pos.z;

            auto* cell = actor->GetParentCell();
            result["cellName"] = cell ? cell->GetName() : "unknown";

            // Hostility
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (player) {
                result["isHostile"] = actor->IsHostileToActor(player);
            }

            // Factions
            json factions = json::array();
            actor->VisitFactions([&](RE::TESFaction* faction, std::int8_t rank) -> bool {
                if (!faction) return true;
                try {
                    json f;
                    f["name"] = faction->GetName() ? faction->GetName() : "";
                    f["rank"] = rank;
                    factions.push_back(f);
                } catch (...) {}
                return true;
            });
            result["factions"] = factions;

            return result;
        } catch (...) {
            return {{"error", "Failed to get NPC info: " + refFormIdHex}};
        }
    }

    json GetFollowers() {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};

        auto* processLists = RE::ProcessLists::GetSingleton();
        if (!processLists) return {{"error", "Process lists not available"}};

        json followers = json::array();

        for (auto& actorHandle : processLists->highActorHandles) {
            auto actorPtr = actorHandle.get();
            if (!actorPtr) continue;

            auto* actor = actorPtr.get();
            if (!actor || actor == player) continue;

            if (!actor->IsPlayerTeammate()) continue;

            try {
                auto* base = actor->GetActorBase();
                auto* avo = actor->AsActorValueOwner();
                auto actorPos = actor->GetPosition();
                auto playerPos = player->GetPosition();

                float dx = actorPos.x - playerPos.x;
                float dy = actorPos.y - playerPos.y;
                float dz = actorPos.z - playerPos.z;
                float distance = std::sqrt(dx * dx + dy * dy + dz * dz);

                json f;
                f["refId"] = std::format("{:08X}", actor->GetFormID());
                f["baseId"] = base ? std::format("{:08X}", base->GetFormID()) : "";
                f["name"] = actor->GetName();
                f["race"] = base && base->GetRace() ? base->GetRace()->GetName() : "unknown";
                f["level"] = actor->GetLevel();
                f["distance"] = distance;
                f["isDead"] = actor->IsDead();
                f["isEssential"] = actor->IsEssential();
                f["isInCombat"] = actor->IsInCombat();

                if (avo) {
                    f["health"] = avo->GetActorValue(RE::ActorValue::kHealth);
                    f["healthMax"] = Helpers::ActorValueMax(actor, RE::ActorValue::kHealth);
                }

                // Class
                if (base && base->npcClass) {
                    f["class"] = base->npcClass->GetName();
                }

                followers.push_back(f);
            } catch (...) {
                continue;
            }
        }

        return {{"followers", followers}, {"count", followers.size()}};
    }

    json GetDetectionLevel(const std::string& refFormIdHex) {
        try {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return {{"error", "Player not available"}};

            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(refFormIdHex));
            if (!form) return {{"error", "Reference not found: " + refFormIdHex}};

            auto* actor = form->As<RE::Actor>();
            if (!actor) return {{"error", "Not an actor: " + refFormIdHex}};

            // Request detection level — returns 0-100 where:
            // -1000 = undetected, 0 = lost, 1-99 = suspicious, 100 = fully detected
            auto level = actor->RequestDetectionLevel(player);

            std::string state;
            if (level <= -1) state = "undetected";
            else if (level == 0) state = "lost";
            else if (level < 100) state = "suspicious";
            else state = "detected";

            return {{"refId", refFormIdHex},
                    {"name", actor->GetName()},
                    {"detectionLevel", level},
                    {"state", state}};
        } catch (...) {
            return {{"error", "Failed to get detection level: " + refFormIdHex}};
        }
    }

    json MoveActorTo(const std::string& actorFormIdHex, const std::string& targetCellOrRefId) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(actorFormIdHex));
            if (!form) return {{"error", "Actor not found: " + actorFormIdHex}};

            auto* actor = form->As<RE::Actor>();
            if (!actor) return {{"error", "Not an actor: " + actorFormIdHex}};

            // Default: move to player
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return {{"error", "Player not available"}};

            if (targetCellOrRefId.empty() || targetCellOrRefId == "player") {
                actor->MoveTo(player);
            } else {
                // Try to look up target as a reference
                auto* targetForm = RE::TESForm::LookupByID(Helpers::ParseFormId(targetCellOrRefId));
                if (targetForm) {
                    auto* targetRef = targetForm->As<RE::TESObjectREFR>();
                    if (targetRef) {
                        actor->MoveTo(targetRef);
                    } else {
                        return {{"error", "Target is not a reference: " + targetCellOrRefId}};
                    }
                } else {
                    // upstream silently moved the actor to the player here, which reports success for a typo
                    return {{"error", "Target not found: " + targetCellOrRefId}};
                }
            }

            return {{"moved", true}, {"actor", actorFormIdHex}, {"name", actor->GetName()}};
        } catch (...) {
            return {{"error", "Failed to move actor: " + actorFormIdHex}};
        }
    }

    json SetRelationshipRank(const std::string& actorFormIdHex, int rank) {
        try {
            auto* actor = Helpers::ResolveActor(actorFormIdHex);
            if (!actor) return {{"error", "Actor not found: " + actorFormIdHex}};

            auto* actorBase = actor->GetActorBase();
            if (!actorBase) return {{"error", "Actor has no base form"}};

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return {{"error", "Player not available"}};
            auto* playerBase = player->GetActorBase();
            if (!playerBase) return {{"error", "Player base not available"}};

            auto* rel = RE::BGSRelationship::GetRelationship(playerBase, actorBase);
            if (!rel) return {{"error", "No relationship found with: " + actorFormIdHex}};

            auto oldLevel = static_cast<int>(rel->level.get());
            rel->level = static_cast<RE::BGSRelationship::RELATIONSHIP_LEVEL>(rank);

            json result;
            result["set"] = true;
            result["actor"] = actor->GetName();
            result["oldRank"] = oldLevel;
            result["newRank"] = rank;
            return result;
        } catch (...) {
            return {{"error", "Failed to set relationship: " + actorFormIdHex}};
        }
    }

    json KillActor(const std::string& refFormIdHex) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(refFormIdHex));
            if (!form) return {{"error", "Reference not found: " + refFormIdHex}};

            auto* actor = form->As<RE::Actor>();
            if (!actor) return {{"error", "Not an actor: " + refFormIdHex}};

            if (actor->IsDead()) return {{"error", "Actor is already dead"}};
            // KillImpl on a DISABLED actor does nothing, yet this used to answer killed:true
            // (the CFTO ferryman, GetDead stayed 0). Refuse it up front; the caller must enable the ref first.
            if (actor->IsDisabled())
                return {{"error", "Actor is disabled (enable it first; a disabled actor cannot die)"},
                        {"refId", refFormIdHex}, {"disabled", true}};

            bool wasEssential = actor->IsEssential();
            bool wasProtected = actor->IsProtected();

            // Remove essential flag to allow kill (runtime flag, one-shot)
            if (wasEssential) {
                auto& flags = actor->GetActorRuntimeData().boolFlags;
                flags.reset(RE::Actor::BOOL_FLAGS::kEssential);
            }

            // KillImmediate skips the death sequence and can leave STANDING corpses.
            // KillImpl is the virtual a normal death runs through (Papyrus Actor.Kill): death event sent, the dying
            // animation / ragdoll plays (ragdollInstant=false keeps the natural fall).
            actor->KillImpl(nullptr, 0.0f, true, false);

            // report what the engine did, not what was asked. If the kill did not take, restore the
            // essential flag we cleared so a failed call leaves the actor as it was.
            const bool dead = actor->IsDead();
            if (!dead && wasEssential)
                actor->GetActorRuntimeData().boolFlags.set(RE::Actor::BOOL_FLAGS::kEssential);
            json r = {{"killed", dead}, {"refId", refFormIdHex}, {"name", actor->GetName()},
                      {"wasEssential", wasEssential}, {"wasProtected", wasProtected}};
            if (!dead) {
                auto* pr = actor->GetActorRuntimeData().currentProcess;
                const auto deferred = (pr && pr->middleHigh) ? pr->middleHigh->unk2F8 : 0u;
                if (deferred) {
                    r["deferredKill"] = deferred;
                    r["error"] = "kill deferred by the engine (deferred-kill count set); re-read IsDead later";
                } else {
                    r["error"] = "KillImpl returned but the actor is not dead (IsDead false)";
                }
            }
            return r;
        } catch (...) {
            return {{"error", "Failed to kill actor: " + refFormIdHex}};
        }
    }

    bool WalkWatcherRunning() { return false; }
    bool StopWalkWatcher(int) { return true; }

    json GetCrosshairRef() {
        auto* pickData = RE::CrosshairPickData::GetSingleton();
        if (!pickData) return {{"error", "Crosshair pick data not available"}};

        json result;

        // Check for targeted object/actor
        auto targetHandle = pickData->target;
        auto targetPtr = targetHandle.get();
        if (targetPtr) {
            auto* ref = targetPtr.get();
            if (ref) {
                result["refId"] = std::format("{:08X}", ref->GetFormID());
                auto* baseForm = ref->GetBaseObject();
                result["baseId"] = baseForm ? std::format("{:08X}", baseForm->GetFormID()) : "";
                result["name"] = ref->GetName();

                // Check if it's an actor
                auto* actor = ref->As<RE::Actor>();
                if (actor) {
                    result["type"] = "actor";
                    result["isActor"] = true;
                    auto* base = actor->GetActorBase();
                    if (base && base->GetRace()) result["race"] = base->GetRace()->GetName();
                    result["level"] = actor->GetLevel();
                    result["isDead"] = actor->IsDead();
                    result["isEssential"] = actor->IsEssential();
                } else {
                    result["type"] = "object";
                    result["isActor"] = false;
                }
                return result;
            }
        }

        // an empty crosshair is a normal answer, not an error (the server turned the
        // error into an opaque "An error occurred invoking")
        return {{"refId", nullptr}, {"targeted", false}, {"message", "Nothing targeted"}};
    }

    // (live gap): CrosshairPickData only holds ACTIVATABLE refs, so a static, tree or rock under the
    // crosshair reads as "Nothing targeted". LookAt casts the camera ray itself against every loaded reference in range:
    // first the 3D's world bounding sphere, then the base object's OBND box in the ref's own space (rotation and scale from
    // its 3D root). Nearest hits first. It tests bounds, not triangles, so a big object's box can claim a point in front of
    // what is actually drawn; the list (not just the first hit) is the answer, and "inside" marks a camera inside a box.
    json LookAt(int limit, float range, bool debug) {
        json near = json::array();
        auto* camera = RE::Main::WorldRootCamera();
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* tes = RE::TES::GetSingleton();
        if (!camera || !player || !tes) return {{"error", "camera, player or TES not available"}};
        const RE::NiPoint3 origin = camera->world.translate;
        RE::NiPoint3 dir = camera->world.rotate * RE::NiPoint3{1.0f, 0.0f, 0.0f};  // Gamebryo cameras look down local +X
        const float len = dir.Length();
        if (len < 1e-6f) return {{"error", "camera direction is degenerate"}};
        dir /= len;

        struct Hit { RE::TESObjectREFR* ref; float dist; const char* method; bool inside; };
        std::vector<Hit> hits;
        std::size_t tested = 0;
        // CommonLib's TES::ForEachReferenceInRange crashed in TESWorldSpace::GetSkyCell
        // with no FormReadable guard. Walk what WalkLoadedModels walks instead (the interior, else the attached grid
        // cells), every cell checked readable; the sky cell holds nothing a camera ray should name, so it is skipped.
        const RE::NiPoint3 playerPos = player->GetPosition();
        std::function<RE::BSContainer::ForEachResult(RE::TESObjectREFR*)> visit;
        // ForEachReferenceInRange tests the player-to-ref ORIGIN distance, so a big ref rooted past `range`
        // whose surface is near the camera was never visited. Walk with a margin; hits are cut by ray distance below.
        constexpr float kRootMargin = 8192.0f;
        auto walkCell = [&](RE::TESObjectCELL* cell, bool needAttached) {
            if (cell && Helpers::FormReadable(cell) && (!needAttached || cell->IsAttached()))
                cell->ForEachReferenceInRange(playerPos, range + kRootMargin, visit);
        };
        visit = [&](RE::TESObjectREFR* ref) -> RE::BSContainer::ForEachResult {
            if (!ref || !Helpers::FormReadable(ref) || ref == player || ref->IsDisabled() || ref->IsDeleted()) return RE::BSContainer::ForEachResult::kContinue;
            auto* root = ref->Get3D();
            if (!root) return RE::BSContainer::ForEachResult::kContinue;
            ++tested;
            const auto& wb = root->worldBound;
            if (debug) {  // refs whose position lies within 800 units of the ray, in front of the camera
                const RE::NiPoint3 rp = ref->GetPosition() - origin;
                const float along = rp.Dot(dir);
                const RE::NiPoint3 perp = rp - dir * along;
                if (along > 0.0f && along < 3000.0f && perp.Length() < 800.0f) {
                    auto* bo = ref->GetBaseObject() ? ref->GetBaseObject()->As<RE::TESBoundObject>() : nullptr;
                    json n = { { "refId", std::format("{:08X}", ref->GetFormID()) },
                        { "baseType", ref->GetBaseObject() ? std::string(RE::FormTypeToString(ref->GetBaseObject()->GetFormType())) : "" },
                        { "along", along }, { "perp", perp.Length() }, { "radius", wb.radius },
                        { "center", { wb.center.x, wb.center.y, wb.center.z } },
                        { "rootPos", { root->world.translate.x, root->world.translate.y, root->world.translate.z } }, { "scale", root->world.scale } };
                    if (bo) n["obnd"] = { bo->boundData.boundMin.x, bo->boundData.boundMin.y, bo->boundData.boundMin.z,
                        bo->boundData.boundMax.x, bo->boundData.boundMax.y, bo->boundData.boundMax.z };
                    if (auto* m = ref->GetBaseObject() ? ref->GetBaseObject()->As<RE::TESModel>() : nullptr; m && m->GetModel()) n["model"] = m->GetModel();
                    near.push_back(std::move(n));
                }
            }
            // sphere prefilter
            const RE::NiPoint3 oc = origin - wb.center;
            const float b = oc.Dot(dir);
            const float c = oc.Dot(oc) - wb.radius * wb.radius;
            // live: statics (rocks) carry radius 0 here (their world bound is not kept up to date), while
            // animated MSTTs had one; so a zero sphere goes straight to the box test instead of being dropped
            const bool hasSphere = wb.radius > 0.0f;
            if (hasSphere && ((c > 0.0f && b > 0.0f) || b * b - c < 0.0f)) return RE::BSContainer::ForEachResult::kContinue;
            const float sphereT = hasSphere ? std::max(0.0f, -b - std::sqrt(std::max(0.0f, b * b - c))) : 0.0f;
            // box test in the ref's own space
            auto* bound = ref->GetBaseObject() ? ref->GetBaseObject()->As<RE::TESBoundObject>() : nullptr;
            if (bound) {
                const auto& bd = bound->boundData;
                const RE::NiPoint3 mn{ float(bd.boundMin.x), float(bd.boundMin.y), float(bd.boundMin.z) };
                const RE::NiPoint3 mx{ float(bd.boundMax.x), float(bd.boundMax.y), float(bd.boundMax.z) };
                const float s = root->world.scale > 0.0f ? root->world.scale : 1.0f;
                if (mx.x > mn.x && mx.y > mn.y && mx.z > mn.z) {
                    const auto rt = root->world.rotate.Transpose();
                    const RE::NiPoint3 lo = rt * (origin - root->world.translate) / s;
                    const RE::NiPoint3 ld = rt * dir;  // unit length kept; distances come out in local units, times s
                    float t0 = -std::numeric_limits<float>::infinity(), t1 = std::numeric_limits<float>::infinity();
                    const float o[3]{ lo.x, lo.y, lo.z }, d[3]{ ld.x, ld.y, ld.z }, a[3]{ mn.x, mn.y, mn.z }, z[3]{ mx.x, mx.y, mx.z };
                    for (int i = 0; i < 3; ++i) {
                        if (std::fabs(d[i]) < 1e-8f) {
                            if (o[i] < a[i] || o[i] > z[i]) return RE::BSContainer::ForEachResult::kContinue;
                        } else {
                            float u = (a[i] - o[i]) / d[i], v = (z[i] - o[i]) / d[i];
                            if (u > v) std::swap(u, v);
                            t0 = std::max(t0, u);
                            t1 = std::min(t1, v);
                        }
                    }
                    if (t0 > t1 || t1 < 0.0f) return RE::BSContainer::ForEachResult::kContinue;
                    const bool inside = t0 < 0.0f;
                    if (!inside && t0 * s > range) return RE::BSContainer::ForEachResult::kContinue;
                    hits.push_back({ ref, (inside ? 0.0f : t0) * s, "box", inside });
                    return RE::BSContainer::ForEachResult::kContinue;
                }
            }
            if (hasSphere && sphereT <= range) hits.push_back({ ref, sphereT, "sphere", c <= 0.0f });  // no usable OBND: the sphere is all we have
            return RE::BSContainer::ForEachResult::kContinue;
        };
        if (auto* in = tes->interiorCell; in && Helpers::FormReadable(in)) {
            walkCell(in, false);
        } else if (auto* grid = tes->gridCells) {
            for (std::uint32_t x = 0; x < grid->length; ++x)
                for (std::uint32_t y = 0; y < grid->length; ++y) walkCell(grid->GetCell(x, y), true);
            // persistent refs (many placed rocks) live in the worldspace's persistent cell. read the field
            // (+0x88) directly; GetSkyCell can create a cell or defer to a parent world.
            if (auto* ws = tes->worldSpace; ws && Helpers::FormReadable(ws)) {
                if (auto* pc = ws->persistentCell; pc && Helpers::FormReadable(pc)) walkCell(pc, false);
            }
        }
        // a box the camera sits inside (a room, a big rock you stand on) sorts after real hits in front
        std::sort(hits.begin(), hits.end(), [](const Hit& x, const Hit& y) {
            if (x.inside != y.inside) return !x.inside;
            return x.dist < y.dist;
        });

        json out;
        out["origin"] = { origin.x, origin.y, origin.z };
        out["direction"] = { dir.x, dir.y, dir.z };
        const float ax = player->GetAngleX(), az = player->GetAngleZ();
        out["playerFacing"] = { std::sin(az) * std::cos(ax), std::cos(az) * std::cos(ax), -std::sin(ax) };  // sanity check
        out["tested"] = tested;
        out["hitCount"] = hits.size();
        auto describeHit = [&](const Hit& hit) {
            auto* ref = hit.ref;
            auto* base = ref->GetBaseObject();
            json h;
            h["refId"] = std::format("{:08X}", ref->GetFormID());
            h["baseId"] = base ? std::format("{:08X}", base->GetFormID()) : "";
            h["baseType"] = base ? std::string(RE::FormTypeToString(base->GetFormType())) : "";
            h["editorId"] = Helpers::EditorId(base);
            h["name"] = ref->GetName();
            if (auto* model = base ? base->As<RE::TESModel>() : nullptr; model && model->GetModel()) h["model"] = model->GetModel();
            if (auto* f = Helpers::DefiningFile(ref)) h["definedIn"] = std::string(f->GetFilename());
            if (auto* f = ref->GetFile(-1)) h["lastChangedBy"] = std::string(f->GetFilename());
            h["distance"] = hit.dist;
            h["method"] = hit.method;
            if (hit.inside) h["cameraInside"] = true;
            const auto p = ref->GetPosition();
            h["pos"] = { p.x, p.y, p.z };
            return h;
        };
        json arr = json::array();
        json insideArr = json::array();
        for (const auto& hit : hits) {
            if (!hit.inside && static_cast<int>(arr.size()) < limit) arr.push_back(describeHit(hit));
            // the rock's box contained the camera; listed apart so the limit never drops it behind water
            if (hit.inside && static_cast<int>(insideArr.size()) < limit) insideArr.push_back(describeHit(hit));
        }
        out["hits"] = std::move(arr);
        out["insideHits"] = std::move(insideArr);
        if (debug) out["near"] = std::move(near);
        if (hits.empty()) out["message"] = "no loaded reference's bounds meet the camera ray within range";
        return out;
    }

    json SetActorValue(const std::string& attribute, float value, const std::string& refId) {
        auto* actor = Helpers::ResolveActor(refId);
        if (!actor) return {{"error", refId.empty() ? "Player not available" : "Actor not found: " + refId}};

        auto av = Helpers::ResolveActorValue(attribute);
        if (!av) return {{"error", "Unknown attribute: " + attribute}};

        auto* avo = actor->AsActorValueOwner();
        if (!avo) return {{"error", "Actor value owner not available"}};

        avo->SetActorValue(*av, value);

        json result;
        result["set"] = true;
        result["attribute"] = attribute;
        result["value"] = value;
        if (!refId.empty() && refId != "player") {
            result["actor"] = refId;
        }
        return result;
    }

    json GetFactions(const std::string& refId) {
        auto* actor = Helpers::ResolveActor(refId);
        if (!actor) return {{"error", refId.empty() ? "Player not available" : "Actor not found: " + refId}};

        json factions = json::array();
        std::unordered_set<RE::FormID> seen;

        auto addFaction = [&](RE::TESFaction* faction, std::int8_t rank) {
            if (!faction || seen.count(faction->GetFormID())) return;
            seen.insert(faction->GetFormID());
            try {
                json f;
                f["formId"] = std::format("{:08X}", faction->GetFormID());
                f["name"] = faction->GetName() ? faction->GetName() : "";
                f["editorId"] = faction->GetFormEditorID() ? faction->GetFormEditorID() : "";
                f["rank"] = rank;
                factions.push_back(f);
            } catch (...) {}
        };

        // 1. Base TESNPC factions (from race/class/record)
        auto* base = actor->GetActorBase();
        if (base) {
            for (auto& factionRank : base->factions) {
                if (factionRank.faction) {
                    addFaction(factionRank.faction, factionRank.rank);
                }
            }
        }

        // 2. Runtime faction changes (via ExtraData)
        auto* extraList = &actor->extraList;
        if (extraList) {
            auto* factionChanges = extraList->GetByType<RE::ExtraFactionChanges>();
            if (factionChanges) {
                for (auto& factionRank : factionChanges->factionChanges) {
                    if (factionRank.faction) {
                        addFaction(factionRank.faction, factionRank.rank);
                    }
                }
            }
        }

        // 3. VisitFactions as fallback for any we missed
        actor->VisitFactions([&](RE::TESFaction* faction, std::int8_t rank) -> bool {
            if (faction) addFaction(faction, rank);
            return true;
        });

        json result;
        result["factions"] = factions;
        result["count"] = factions.size();
        if (!refId.empty() && refId != "player") {
            result["refId"] = refId;
            result["name"] = actor->GetName();
        }
        return result;
    }

    json PlayIdle(const std::string& idleFormIdHex, const std::string& refId) {
        auto* actor = Helpers::ResolveActor(refId);
        if (!actor) return {{"error", "Actor not found: " + refId}};

        auto* idle = RE::TESForm::LookupByID<RE::TESIdleForm>(Helpers::ParseFormId(idleFormIdHex));
        if (!idle) return {{"error", "Idle form not found: " + idleFormIdHex}};

        auto* process = actor->GetActorRuntimeData().currentProcess;
        if (!process) return {{"error", "Actor has no AI process (too far away?)"}};

        bool played = process->PlayIdle(actor, idle, nullptr);
        auto refIdStr = std::format("{:08X}", actor->GetFormID());
        json result;
        result["success"] = played;
        result["target"] = actor->GetName();
        result["targetRefId"] = refIdStr;
        result["idleFormId"] = idleFormIdHex;
        result["idleName"] = idle->GetFormEditorID() ? idle->GetFormEditorID() : "";
        result["animFile"] = idle->animFileName.c_str() ? idle->animFileName.c_str() : "";
        result["animEvent"] = idle->animEventName.c_str() ? idle->animEventName.c_str() : "";
        return result;
    }

    json GetCurrentIdle(const std::string& refId) {
        auto* actor = Helpers::ResolveActor(refId);
        if (!actor) return {{"error", "Actor not found: " + refId}};

        auto* process = actor->GetActorRuntimeData().currentProcess;
        if (!process) return {{"error", "Actor has no AI process"}};

        auto* high = process->high;
        if (!high) return {{"currentIdle", nullptr}, {"target", actor->GetName()}};

        auto* idle = high->currentProcessIdle;
        if (!idle) return {{"currentIdle", nullptr}, {"target", actor->GetName()}};

        auto actorRefId = std::format("{:08X}", actor->GetFormID());
        auto idleFormId = std::format("{:08X}", idle->GetFormID());
        json idleInfo;
        idleInfo["formId"] = idleFormId;
        idleInfo["editorId"] = idle->GetFormEditorID() ? idle->GetFormEditorID() : "";
        idleInfo["animFile"] = idle->animFileName.c_str() ? idle->animFileName.c_str() : "";
        idleInfo["animEvent"] = idle->animEventName.c_str() ? idle->animEventName.c_str() : "";

        json result;
        result["target"] = actor->GetName();
        result["targetRefId"] = actorRefId;
        result["currentIdle"] = idleInfo;
        return result;
    }

    json StopIdle(const std::string& refId) {
        auto* actor = Helpers::ResolveActor(refId);
        if (!actor) return {{"error", "Actor not found: " + refId}};

        auto* process = actor->GetActorRuntimeData().currentProcess;
        if (!process) return {{"error", "Actor has no AI process"}};

        process->StopCurrentIdle(actor, true);
        auto refIdStr = std::format("{:08X}", actor->GetFormID());
        json result;
        result["stopped"] = true;
        result["target"] = actor->GetName();
        result["targetRefId"] = refIdStr;
        return result;
    }

    // live actor counts per AI process level, so "NPCs float / lose lip sync in crowds" is a measurement against
    // Actor Limit Fix's raised caps instead of a guess. Read on the game thread.
    json GetActorLimits() {
        auto* pl = RE::ProcessLists::GetSingleton();
        if (!pl) return {{"error", "ProcessLists not available"}};
        json r;
        r["numberHighActors"] = pl->numberHighActors;
        r["high"] = pl->highActorHandles.size();
        r["middleHigh"] = pl->middleHighActorHandles.size();
        r["middleLow"] = pl->middleLowActorHandles.size();
        r["low"] = pl->lowActorHandles.size();
        // these are AI process-level populations, NOT Actor Limit Fix's capped counters (face-morph
        // setting, movement allowance, its own nearby-actor array), which this does not read
        r["note"] = "AI process-level populations; a crowd sizing, not a reading of Actor Limit Fix's morph/mover/"
                    "nearby-array caps";
        return r;
    }

    // actors whose behaviour-graph flags disagree with their actor state (stuck sneak, block, attack, sprint),
    // the condition Auto Follower Sneak Fix polls for, read-only. Only graph variables the graph actually has are compared.
    json GetStuckAnimStates() {
        auto* pl = RE::ProcessLists::GetSingleton();
        if (!pl) return {{"error", "ProcessLists not available"}};
        json stuck = json::array();
        int checked = 0;
        auto check = [&](RE::Actor* a) {
            if (!a || a->IsDead()) return RE::BSContainer::ForEachResult::kContinue;
            auto* st = a->AsActorState();
            // no IsBlocking -- Actor::IsBlocking reads that same graph variable, so it can never disagree
            const std::pair<const char*, bool> want[] = {
                {"IsSneaking", a->IsSneaking()},
                {"IsAttacking", a->IsAttacking()},
                {"IsSprinting", st && st->IsSprinting()},
            };
            json bad = json::array();
            bool read = false;
            for (auto& [var, state] : want) {
                bool g = false;
                if (a->GetGraphVariableBool(var, g)) {
                    read = true;
                    if (g != state) {
                        bad.push_back({{"variable", var}, {"graph", g}, {"actorState", state}});
                    }
                }
            }
            if (read) ++checked;     // only actors whose graph was actually compared
            if (!bad.empty()) {
                stuck.push_back({{"refId", std::format("{:08X}", a->GetFormID())}, {"name", a->GetName()},
                                 {"mismatches", bad}});
            }
            return RE::BSContainer::ForEachResult::kContinue;
        };
        pl->ForEachHighActor(check);
        if (auto* player = RE::PlayerCharacter::GetSingleton()) check(player);
        return {{"checked", checked}, {"stuckCount", stuck.size()}, {"stuck", stuck}};
    }

}
