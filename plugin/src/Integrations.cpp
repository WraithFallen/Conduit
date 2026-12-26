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

    // live record preview: set a weapon's or armor's numeric fields in memory for this session, so a patch
    // is judged in game before it is written to a plugin. A testing aid, never a fix path: the base record is written
    // directly (no change flags), and none of these fields has a save payload, so nothing reaches the save; a relaunch
    // restores the plugin values. Gold value is NOT previewable: the engine saves it when the record's
    // value change flag is already set (e.g. after SetItemValue), so a preview could be carried into a save.
    // Each field's value before its FIRST preview this session is kept, so RevertRecordPreview restores only the fields
    // it changed. Game thread only.
    namespace {
        struct Preview { RE::FormType type; json fields; };   // fields: name -> value before the first preview
        std::map<RE::FormID, Preview> g_previews;

        // decimals: how many decimal places the field can hold (0 = whole numbers; armorRating is stored x100)
        struct FieldSpec { const char* name; double lo; double hi; int decimals; };
        constexpr FieldSpec kWeaponFields[] = {
            {"damage", 0, 65535, 0}, {"weight", 0, 100000, -1}, {"speed", 0.01, 100, -1}, {"reach", 0.01, 100, -1},
            {"critDamage", 0, 65535, 0}};
        constexpr FieldSpec kArmorFields[] = {{"armorRating", 0, 42949672.95, 2}, {"weight", 0, 100000, -1}};

        // flicker / pulse are 0 or 1; the light's type (spot, shadow) is not offered
        constexpr FieldSpec kLightFields[] = {
            {"red", 0, 255, 0}, {"green", 0, 255, 0}, {"blue", 0, 255, 0}, {"radius", 1, 20000, 0}, {"fade", 0, 100, -1},
            {"flicker", 0, 1, 0}, {"pulse", 0, 1, 0}, {"flickerIntensity", 0, 10, -1}, {"flickerMovement", 0, 1000, -1}};

        json SnapshotFields(RE::TESForm* f) {
            if (auto* l = f->As<RE::TESObjectLIGH>())
                return {{"red", l->data.color.red}, {"green", l->data.color.green}, {"blue", l->data.color.blue},
                        {"radius", l->data.radius}, {"fade", l->fade},
                        {"flicker", l->data.flags.any(RE::TES_LIGHT_FLAGS::kFlicker) ? 1 : 0},
                        {"pulse", l->data.flags.any(RE::TES_LIGHT_FLAGS::kPulse) ? 1 : 0},
                        {"flickerIntensity", l->data.flickerIntensityAmplitude}, {"flickerMovement", l->data.flickerMovementAmplitude}};
            if (auto* w = f->As<RE::TESObjectWEAP>())
                return {{"damage", w->attackDamage}, {"weight", w->weight}, {"speed", w->weaponData.speed},
                        {"reach", w->weaponData.reach}, {"critDamage", w->criticalData.damage}};
            if (auto* a = f->As<RE::TESObjectARMO>())
                return {{"armorRating", a->armorRating / 100.0}, {"weight", a->weight}};
            return nullptr;
        }

        // the change as housecarl_apply ops (one Color op for the three channels)
        json LightOps(RE::TESObjectLIGH* l, const json& original) {
            json ops = json::array();
            const std::string id = Helpers::RecordName(l);
            if (id.empty()) return ops;
            const json now = SnapshotFields(l);
            auto set = [&](const char* path, std::string v, const char* op = "Set") {
                ops.push_back({{"formid", id}, {"field_path", path}, {"op", op}, {"value", std::move(v)}});
            };
            bool colour = false;
            for (const auto& [k, was] : original.items()) {
                if (now[k] == was) continue;
                if (k == "red" || k == "green" || k == "blue") colour = true;
                else if (k == "radius") set("Radius", std::format("{}", l->data.radius));
                else if (k == "fade") set("FadeValue", std::format("{}", l->fade));
                else if (k == "flicker") set("Flags", "Flicker", now[k] == 1 ? "Add" : "Remove");
                else if (k == "pulse") set("Flags", "Pulse", now[k] == 1 ? "Add" : "Remove");
                else if (k == "flickerIntensity") set("FlickerIntensityAmplitude", std::format("{}", l->data.flickerIntensityAmplitude));
                else if (k == "flickerMovement") set("FlickerMovementAmplitude", std::format("{}", l->data.flickerMovementAmplitude));
            }
            if (colour) set("Color", std::format("{}, {}, {}, 0", l->data.color.red, l->data.color.green, l->data.color.blue));
            return ops;
        }

        void WriteField(RE::TESForm* f, const std::string& k, double v) {
            if (auto* l = f->As<RE::TESObjectLIGH>()) {
                auto flag = [&](RE::TES_LIGHT_FLAGS b) { if (v != 0.0) l->data.flags.set(b); else l->data.flags.reset(b); };
                if (k == "red") l->data.color.red = static_cast<std::uint8_t>(v);
                else if (k == "green") l->data.color.green = static_cast<std::uint8_t>(v);
                else if (k == "blue") l->data.color.blue = static_cast<std::uint8_t>(v);
                else if (k == "radius") l->data.radius = static_cast<std::uint32_t>(v);
                else if (k == "fade") l->fade = static_cast<float>(v);
                else if (k == "flicker") flag(RE::TES_LIGHT_FLAGS::kFlicker);
                else if (k == "pulse") flag(RE::TES_LIGHT_FLAGS::kPulse);
                else if (k == "flickerIntensity") l->data.flickerIntensityAmplitude = static_cast<float>(v);
                else if (k == "flickerMovement") l->data.flickerMovementAmplitude = static_cast<float>(v);
                return;
            }
            if (auto* w = f->As<RE::TESObjectWEAP>()) {
                if (k == "damage") w->attackDamage = static_cast<std::uint16_t>(v);
                else if (k == "weight") w->weight = static_cast<float>(v);
                else if (k == "speed") w->weaponData.speed = static_cast<float>(v);
                else if (k == "reach") w->weaponData.reach = static_cast<float>(v);
                else if (k == "critDamage") w->criticalData.damage = static_cast<std::uint16_t>(v);
            } else if (auto* a = f->As<RE::TESObjectARMO>()) {
                if (k == "armorRating") a->armorRating = static_cast<std::uint32_t>(std::llround(v * 100.0));
                else if (k == "weight") a->weight = static_cast<float>(v);
            }
        }
    }

    json PreviewRecordFields(const std::string& idText, const json& fields) {
        RE::TESForm* form = nullptr;
        try { form = RE::TESForm::LookupByID(Helpers::ParseFormId(idText)); } catch (...) {}
        if (!form) return {{"error", std::format("no form {}", idText)}};
        const bool isWeap = form->As<RE::TESObjectWEAP>() != nullptr;
        auto* light = form->As<RE::TESObjectLIGH>();
        if (!isWeap && !light && !form->As<RE::TESObjectARMO>())
            return {{"error", std::format("{:08X} is a {}: only weapons, armor and lights can be previewed so far",
                                          form->GetFormID(), RE::FormTypeToString(form->GetFormType()))}};
        if (!fields.is_object() || fields.empty()) return {{"error", "fields must be a non-empty JSON object"}};
        const auto* specs = light ? kLightFields : isWeap ? kWeaponFields : kArmorFields;
        const std::size_t nSpecs = light ? std::size(kLightFields) : isWeap ? std::size(kWeaponFields) : std::size(kArmorFields);
        // Check every field before writing any, so a call is applied whole or not at all.
        std::vector<std::pair<std::string, double>> todo;
        for (const auto& [k, v] : fields.items()) {
            const FieldSpec* spec = nullptr;
            for (std::size_t i = 0; i < nSpecs; ++i) if (k == specs[i].name) spec = &specs[i];
            if (!spec) {
                std::string names;
                for (std::size_t i = 0; i < nSpecs; ++i) names += (i ? ", " : "") + std::string(specs[i].name);
                return {{"error", std::format("'{}' is not a previewable {} field. Fields: {}", k, light ? "light" : isWeap ? "weapon" : "armor", names)}};
            }
            if (!v.is_number()) return {{"error", std::format("'{}' must be a number", k)}};
            const double d = v.get<double>();
            if (!std::isfinite(d) || d < spec->lo || d > spec->hi)
                return {{"error", std::format("'{}' = {} is outside {}..{}", k, d, spec->lo, spec->hi)}};
            if (spec->decimals >= 0) {   // refuse what the field cannot hold instead of truncating it
                const double scaled = d * std::pow(10.0, spec->decimals);
                if (std::fabs(scaled - std::round(scaled)) > 1e-6)
                    return {{"error", spec->decimals == 0
                                          ? std::format("'{}' must be a whole number (got {})", k, d)
                                          : std::format("'{}' holds at most {} decimal places (got {})", k, spec->decimals, d)}};
            }
            todo.emplace_back(k, d);
        }
        const auto fid = form->GetFormID();
        const json before = SnapshotFields(form);
        auto& p = g_previews.try_emplace(fid, Preview{form->GetFormType(), json::object()}).first->second;
        if (p.type != form->GetFormType()) p = Preview{form->GetFormType(), json::object()};   // the ID now names another record
        for (const auto& [k, d] : todo) {
            if (!p.fields.contains(k)) p.fields[k] = before[k];   // each field's value before its FIRST preview
            WriteField(form, k, d);
        }
        json r = {{"id", std::format("{:08X}", fid)}, {"type", RE::FormTypeToString(form->GetFormType())},
                  {"before", before}, {"now", SnapshotFields(form)}, {"original", p.fields},
                  {"note", "Session only: not saved, gone after a relaunch; revert_record_preview puts back the values "
                           "the previewed fields had before their first preview (weights are stored as 32-bit floats, "
                           "so 'now' shows the nearest float). Gear already worn or in an inventory may show the old "
                           "values until it is re-equipped or the menu reopens."}};
        if (light) {
            r["rebuiltLights"] = RefEdit::RebuildRefsOf(fid);
            r["patchOps"] = LightOps(light, p.fields);
            r["note"] = "Session only: not saved, gone after a relaunch; revert_record_preview puts the original back. Every "
                        "loaded light of this base was rebuilt (rebuiltLights); lights carried by actors or built into meshes "
                        "are not. A placed light may add its own offset: edit_ref lightRadius / lightFade changes just one.";
        }
        r["editorId"] = Helpers::EditorId(form);
        return r;
    }

    json RevertRecordPreview(const std::string& idText) {
        json reverted = json::array(), notReverted = json::array();
        // write back only the fields this session previewed, only into a record of the same type, and
        // keep the entry (reported) when the record cannot be found or the ID now names another type, so nothing is lost.
        auto revertOne = [&](RE::FormID fid, const Preview& p) -> bool {
            auto* form = RE::TESForm::LookupByID(fid);
            const std::string id = std::format("{:08X}", fid);
            if (!form) { notReverted.push_back({{"id", id}, {"why", "not found now; kept, try again later"}}); return false; }
            if (form->GetFormType() != p.type) {
                notReverted.push_back({{"id", id}, {"why", "the ID now names a different record type; kept"}});
                return false;
            }
            for (const auto& [k, v] : p.fields.items()) WriteField(form, k, v.get<double>());
            if (form->Is(RE::FormType::Light)) RefEdit::RebuildRefsOf(fid);
            reverted.push_back(id);
            return true;
        };
        if (idText == "all") {
            for (auto it = g_previews.begin(); it != g_previews.end();)
                it = revertOne(it->first, it->second) ? g_previews.erase(it) : std::next(it);
        } else {
            RE::FormID fid = 0;
            try { fid = Helpers::ParseFormId(idText); } catch (...) {}
            const auto it = g_previews.find(fid);
            if (it == g_previews.end())
                return {{"error", std::format("{} has no preview to revert ('all' reverts every one)", idText)}};
            if (revertOne(it->first, it->second)) g_previews.erase(it);
        }
        return {{"reverted", reverted}, {"notReverted", notReverted}, {"stillPreviewed", g_previews.size()}};
    }

    json GetFixCounters() {
        return {{"miin", ReadExport(L"Miin.dll", "Miin", "Miin_Stats")},
                {"guardSection", ReadGuardSection()},
                {"note", "Counts are what each plugin recorded since this game launched; a catch counter proves the "
                         "plugin's own branch ran, not what the engine would have done without it."}};
    }

}
