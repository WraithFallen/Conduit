#include "Integrations.h"
#include "RefEdit.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <windows.h>  // after every CommonLibSSE include

#include "common/miin_guard_telemetry.hpp"

#include "Helpers.h"

#include <format>
#include <optional>
#include <string>
#include <vector>

namespace Conduit::Integrations {

    namespace {
        // Each export is looked up on every call (cheap), so a missing or disabled plugin is reported, not cached.
        // Our plugins' exports share one contract: int Fn(char* buf, int len) -> JSON length needed, written only when it
        // fits, -1 on an internal error.
        json ReadExport(const wchar_t* dll, const char* plugin, const char* exportName) {
            HMODULE mod = GetModuleHandleW(dll);
            if (!mod) return {{"loaded", false}, {"note", std::string(plugin) + " is not loaded in this game"}};
            using fn_t = int (*)(char*, int);
            auto fn = reinterpret_cast<fn_t>(GetProcAddress(mod, exportName));
            if (!fn) return {{"loaded", true}, {"error", std::string("this ") + plugin + " build has no " + exportName + " export (an older build)"}};
            std::vector<char> buf(16384);
            for (int attempt = 0; attempt < 3; ++attempt) {
                const int need = fn(buf.data(), static_cast<int>(buf.size()));
                if (need < 0) return {{"loaded", true}, {"error", std::string(exportName) + " returned an error"}};
                if (static_cast<std::size_t>(need) < buf.size()) {
                    auto parsed = json::parse(std::string(buf.data(), static_cast<std::size_t>(need)), nullptr, false);
                    if (parsed.is_discarded()) return {{"loaded", true}, {"error", std::string(exportName) + " returned malformed JSON"}};
                    parsed["loaded"] = true;
                    return parsed;
                }
                buf.resize(static_cast<std::size_t>(need) + 1024);  // output grew between calls: retry larger
            }
            return {{"loaded", true}, {"error", std::string(exportName) + " output kept growing; gave up after 3 tries"}};
        }

        json ReadGuardSection() {
            const auto* blk = miin::telemetry::openForRead();
            if (!blk) return {{"present", false}, {"note", "no guard telemetry section: no guard plugin or Miin created it"}};
            // openForRead maps a fresh view each call; copy the slots out first, then unmap, so an exception while
            // building JSON can't leave the view mapped.
            miin::telemetry::GuardSlot slots[miin::telemetry::kMaxSlots];
            const auto n = blk->slotCount < miin::telemetry::kMaxSlots ? blk->slotCount : miin::telemetry::kMaxSlots;
            std::memcpy(slots, blk->slots, sizeof(miin::telemetry::GuardSlot) * n);
            UnmapViewOfFile(blk);
            json guards = json::array();
            for (std::uint32_t i = 0; i < n; ++i) {
                const auto& s = slots[i];
                if (!s.name[0]) continue;
                std::string name(s.name, strnlen(s.name, miin::telemetry::kNameLen));
                guards.push_back({{"name", name}, {"armed", s.armed == 1}, {"fired", s.fireCount}});
            }
            return {{"present", true}, {"guards", guards}};
        }
    }

    namespace {
        // What a distributed form looks like on an NPC base record, by the form's type. nullopt = a type SPID-style
        // distribution does not put on an NPC base (the caller reports it, never guesses).
        std::optional<bool> NpcHas(RE::TESNPC* npc, RE::TESForm* value) {
            switch (value->GetFormType()) {
            case RE::FormType::Spell:
                return npc->actorEffects && npc->actorEffects->GetIndex(value->As<RE::SpellItem>()).has_value();
            case RE::FormType::LeveledSpell:
                return npc->actorEffects && npc->actorEffects->GetIndex(value->As<RE::TESLevSpell>()).has_value();
            case RE::FormType::Shout:
                return npc->actorEffects && npc->actorEffects->GetIndex(value->As<RE::TESShout>()).has_value();
            case RE::FormType::Perk:
                for (std::uint32_t i = 0; npc->perks && i < npc->perkCount; ++i)
                    if (npc->perks[i].perk == value) return true;
                return false;
            case RE::FormType::Keyword:
                return npc->HasKeyword(value->As<RE::BGSKeyword>());
            case RE::FormType::Faction:
                // SPID's PC-level-mult rollback leaves the faction in the array at rank -1 (not a member)
                for (const auto& f : npc->factions)
                    if (f.faction == value && f.rank >= 0) return true;
                return false;
            case RE::FormType::Package:
                for (auto* p : npc->aiPackages.packages)
                    if (p == value) return true;
                return false;
            default:
                if (auto* obj = value->As<RE::TESBoundObject>()) {
                    // an armor SPID hands out as Skin lands in the base skin slot, not the container
                    if (value->Is(RE::FormType::Armor) && npc->skin == value) return true;
                    return npc->CountObjectsInContainer(obj) > 0;
                }
                return std::nullopt;
            }
        }

        // KID and SPID give a created keyword its name on the object and put it in the keyword array, but
        // not necessarily in the global EditorID map; search the array when the map has no entry.
        RE::TESForm* KeywordByName(const std::string& name) {
            auto* dh = RE::TESDataHandler::GetSingleton();
            if (!dh) return nullptr;
            for (auto* kw : dh->GetFormArray<RE::BGSKeyword>()) {
                const char* id = kw ? kw->GetFormEditorID() : nullptr;
                if (id && _stricmp(id, name.c_str()) == 0) return kw;
            }
            return nullptr;
        }

        constexpr std::size_t kMaxTargets = 5000;  // one game-thread task must stay well inside the 5 s budget
    }

    json CheckDistribution(const std::string& valueId, const json& npcIds) {
        RE::TESForm* value = nullptr;
        try { value = RE::TESForm::LookupByID(Helpers::ParseFormId(valueId)); } catch (...) {}
        // A keyword KID or SPID creates at runtime has no FormID offline, only the name the INI gives it: take an
        // EditorID too (the game keeps keyword EditorIDs; most other types need powerofthree's Tweaks).
        if (!value) value = RE::TESForm::LookupByEditorID(valueId);
        if (!value) value = KeywordByName(valueId);
        if (!value) return {{"error", "Form not found by FormID or EditorID: " + valueId}};
        if (!npcIds.is_array()) return {{"error", "npcs must be a JSON array of NPC base FormIDs"}};
        if (npcIds.size() > kMaxTargets)
            return {{"error", std::format("{} records in one call; split it into batches of at most {}", npcIds.size(), kMaxTargets)}};
        // SPID applies Outfit and Death Outfit to the ACTOR (the base default outfit is only swapped
        // temporarily), so a base record cannot show them; only a SleepOutfit lands on the base. Say so up front.
        if (value->Is(RE::FormType::Outfit))
            return {{"error", "SPID applies Outfit and Death Outfit lines to each actor, not the base record; check a loaded "
                              "actor's worn items (GetEquippedItems). Only SleepOutfit lands on the base, and is not checked here."}};
        json has = json::array(), missing = json::array(), skipped = json::array();
        for (const auto& id : npcIds) {
            const std::string s = id.is_string() ? id.get<std::string>() : std::string();
            RE::TESForm* form = nullptr;
            try { form = RE::TESForm::LookupByID(Helpers::ParseFormId(s)); } catch (...) {}
            if (!form) { skipped.push_back({{"id", s}, {"why", "not found"}}); continue; }
            auto* npc = form->As<RE::TESNPC>();
            if (!npc) {
                // KID: a keyword on any record that carries keywords (weapons, armor, potions, ...).
                auto* kwForm = form->As<RE::BGSKeywordForm>();
                auto* kw = value->As<RE::BGSKeyword>();
                if (!kw || !kwForm) {
                    skipped.push_back({{"id", s}, {"why", kw ? "this record type carries no keywords"
                                                              : "not an NPC base record (only a keyword can be checked on other records)"}});
                    continue;
                }
                (kwForm->HasKeyword(kw) ? has : missing).push_back(std::format("{:08X}", form->GetFormID()));
                continue;
            }
            const auto r = NpcHas(npc, value);
            if (!r) return {{"error", std::format("{} is a {}: not checked on NPC base records yet (spells, levelled "
                                                  "spells, shouts, perks, keywords, factions, packages, skins and items are)",
                                                  valueId, RE::FormTypeToString(value->GetFormType()))}};
            (*r ? has : missing).push_back(std::format("{:08X}", npc->GetFormID()));
        }
        return {{"value", std::format("{:08X}", value->GetFormID())}, {"valueType", RE::FormTypeToString(value->GetFormType())},
                {"checked", has.size() + missing.size()}, {"has", has.size()}, {"missingCount", missing.size()},
                {"missing", missing}, {"skipped", skipped},
                {"note", "Read from the base records in memory at this moment. KID applies at data load; SPID 7 applies "
                         "when each actor LOADS, so for SPID a 'missing' NPC that has not loaded "
                         "this session proves nothing: check loaded actors only."}};
    }

    namespace {
        json FormRef(const RE::TESForm* f) {
            if (!f) return nullptr;
            json r = {{"formId", std::format("{:08X}", f->GetFormID())}};
            if (const char* e = f->GetFormEditorID(); e && e[0]) r["editorId"] = Helpers::Utf8(e);  // cp1252 EditorIDs
            return r;
        }
        json Keywords(const RE::BGSKeywordForm* kf) {
            json a = json::array();
            for (std::uint32_t i = 0; kf && kf->keywords && i < kf->numKeywords; ++i)
                if (kf->keywords[i]) a.push_back(FormRef(kf->keywords[i]));
            return a;
        }
    }

    // Step 2, SkyPatcher: it edits records' own fields at runtime and publishes no read interface either. Read the
    // fields it touches (weapon sounds, impact data, model, stats; armor rating, value, weight, keywords) off
    // the records in memory, to compare with houseCARL's post-SkyPatcher state. Game thread.
    json ReadRecordFields(const json& ids) {
        if (!ids.is_array()) return {{"error", "formIds must be a JSON array"}};
        if (ids.size() > 2000) return {{"error", std::format("{} records in one call; at most 2000", ids.size())}};
        json out = json::array();
        for (const auto& id : ids) {
            const std::string s = id.is_string() ? id.get<std::string>() : std::string();
            RE::TESForm* form = nullptr;
            try { form = RE::TESForm::LookupByID(Helpers::ParseFormId(s)); } catch (...) {}
            if (!form) { out.push_back({{"id", s}, {"error", "not found"}}); continue; }
            json r = {{"id", std::format("{:08X}", form->GetFormID())}, {"type", RE::FormTypeToString(form->GetFormType())}};
            if (const char* e = form->GetFormEditorID(); e && e[0]) r["editorId"] = Helpers::Utf8(e);  // cp1252 EditorIDs
            if (auto* w = form->As<RE::TESObjectWEAP>()) {
                r["damage"] = w->attackDamage;
                r["value"] = w->value;
                r["weight"] = w->weight;
                r["speed"] = w->weaponData.speed;
                r["reach"] = w->weaponData.reach;
                r["critDamage"] = w->criticalData.damage;
                r["attackSound"] = FormRef(w->attackSound);
                r["attackFailSound"] = FormRef(w->attackFailSound);
                r["equipSound"] = FormRef(w->equipSound);
                r["unequipSound"] = FormRef(w->unequipSound);
                r["impactDataSet"] = FormRef(w->impactDataSet);
                r["model"] = Helpers::Utf8(w->GetModel());
                r["keywords"] = Keywords(w);
            } else if (auto* a = form->As<RE::TESObjectARMO>()) {
                r["armorRating"] = a->armorRating / 100.0;  // stored as CK value x 100
                r["value"] = a->value;
                r["weight"] = a->weight;
                r["keywords"] = Keywords(a);
            } else {
                r["error"] = "only weapons and armor are read so far";
            }
            out.push_back(std::move(r));
        }
        return {{"records", out},
                {"note", "Values as the game holds them now, after plugins and SkyPatcher's runtime edits."}};
    }

    json GetFixCounters() {
        return {{"miin", ReadExport(L"Miin.dll", "Miin", "Miin_Stats")},
                {"guardSection", ReadGuardSection()},
                {"note", "Counts are what each plugin recorded since this game launched; a catch counter proves the "
                         "plugin's own branch ran, not what the engine would have done without it."}};
    }

}
