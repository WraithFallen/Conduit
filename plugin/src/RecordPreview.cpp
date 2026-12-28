#include "RecordPreview.h"
#include "Helpers.h"
#include "RefEdit.h"
#include "TaskQueue.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <cmath>
#include <format>
#include <functional>
#include <map>
#include <string>
#include <vector>

// A testing aid, never a fix path: the base record is written directly, without change flags, and a relaunch restores the plugin
// values. What a save could carry is either not offered (gold value; records made in game; the player) or taken back while a save is written (people). Each field's value before its FIRST
// preview of the session is kept, so a revert restores only the fields it changed.
// Field names of the newer kinds are houseCARL's own paths, so a value found here goes into a patch as it stands (patchOps).

namespace Conduit::RecordPreview {
    namespace {
        // decimals: how many places the field can hold (0 = whole numbers, -1 = any). group: colour channels are one value in a plugin
        struct Field {
            std::string name;
            double lo, hi;
            int decimals;
            std::function<double()> get;
            std::function<void(double)> set;
            std::string path;
            int channel = -1;   // 0 red, 1 green, 2 blue
        };
        struct Preview { RE::FormType type; json fields; };   // name -> value before the first preview
        std::map<std::string, Preview> g_previews;            // FormID text or setting name

        std::string Lower(std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        template <class T>
        Field Num(std::string name, T& at, double lo, double hi, std::string path = {}) {
            const int decimals = std::is_integral_v<T> ? 0 : -1;
            if (path.empty()) path = name;
            return { std::move(name), lo, hi, decimals, [&at]() { return static_cast<double>(at); }, [&at](double v) { at = static_cast<T>(v); }, std::move(path) };
        }
        // a share of 1 the plugin and the game keep as a byte
        Field Share(std::string name, std::uint8_t& at) {
            std::string path = name;
            return { std::move(name), 0, 1, -1, [&at]() { return std::round(at / 255.0 * 1000.0) / 1000.0; }, [&at](double v) { at = static_cast<std::uint8_t>(std::lround(v * 255.0)); }, std::move(path) };
        }
        void Colour(std::vector<Field>& out, const std::string& name, RE::Color& c, bool plain = false) {
            static constexpr const char* channels[] = { "red", "green", "blue" };
            std::uint8_t* at[] = { &c.red, &c.green, &c.blue };
            for (int i = 0; i < 3; ++i) {
                out.push_back(Num(plain ? channels[i] : name + "." + channels[i], *at[i], 0, 255, name));
                out.back().channel = i;
            }
        }

        std::vector<Field> FieldsOf(RE::TESForm* f) {
            std::vector<Field> out;
            if (auto* w = f->As<RE::TESObjectWEAP>()) {
                out = { Num("damage", w->attackDamage, 0, 65535, "BasicStats.Damage"), Num("weight", w->weight, 0, 100000, "BasicStats.Weight"),
                        Num("speed", w->weaponData.speed, 0.01, 100, "Data.Speed"), Num("reach", w->weaponData.reach, 0.01, 100, "Data.Reach"),
                        Num("critDamage", w->criticalData.damage, 0, 65535, "Critical.Damage") };
            } else if (auto* a = f->As<RE::TESObjectARMO>()) {
                auto& rating = a->armorRating;   // stored x100
                out = { { "armorRating", 0, 42949672.95, 2, [&rating]() { return rating / 100.0; }, [&rating](double v) { rating = static_cast<std::uint32_t>(std::llround(v * 100.0)); }, "ArmorRating" },
                        Num("weight", a->weight, 0, 100000, "Weight") };
            } else if (auto* l = f->As<RE::TESObjectLIGH>()) {
                Colour(out, "Color", l->data.color, true);
                out.push_back(Num("radius", l->data.radius, 1, 20000, "Radius"));
                out.push_back(Num("fade", l->fade, 0, 100, "FadeValue"));
                for (auto [name, flag] : { std::pair{ "flicker", RE::TES_LIGHT_FLAGS::kFlicker }, std::pair{ "pulse", RE::TES_LIGHT_FLAGS::kPulse } })
                    out.push_back({ name, 0, 1, 0, [l, flag]() { return l->data.flags.any(flag) ? 1.0 : 0.0; },
                                    [l, flag](double v) { if (v != 0.0) l->data.flags.set(flag); else l->data.flags.reset(flag); }, "Flags" });
                out.push_back(Num("flickerIntensity", l->data.flickerIntensityAmplitude, 0, 10, "FlickerIntensityAmplitude"));
                out.push_back(Num("flickerMovement", l->data.flickerMovementAmplitude, 0, 1000, "FlickerMovementAmplitude"));
            } else if (auto* t = f->As<RE::TESWeather>()) {
                static constexpr const char* kinds[] = { "SkyUpperColor", "FogNearColor", "UnknownColor", "AmbientColor", "SunlightColor", "SunColor", "StarsColor", "SkyLowerColor",
                    "HorizonColor", "EffectLightingColor", "CloudLodDiffuseColor", "CloudLodAmbientColor", "FogFarColor", "SkyStaticsColor", "WaterMultiplierColor", "SunGlareColor", "MoonGlareColor" };
                static_assert(std::size(kinds) == RE::TESWeather::ColorTypes::kTotal);
                static constexpr const char* times[] = { "Sunrise", "Day", "Sunset", "Night" };
                auto& g = t->fogData;
                out = { Num("FogDistanceDayNear", g.dayNear, -1000000, 1000000), Num("FogDistanceDayFar", g.dayFar, 0, 10000000), Num("FogDistanceNightNear", g.nightNear, -1000000, 1000000),
                        Num("FogDistanceNightFar", g.nightFar, 0, 10000000), Num("FogDistanceDayPower", g.dayPower, 0, 100), Num("FogDistanceNightPower", g.nightPower, 0, 100),
                        Num("FogDistanceDayMax", g.dayMax, 0, 1), Num("FogDistanceNightMax", g.nightMax, 0, 1),
                        Share("WindSpeed", t->data.windSpeed), Share("SunGlare", reinterpret_cast<std::uint8_t&>(t->data.sunGlare)), Share("SunDamage", reinterpret_cast<std::uint8_t&>(t->data.sunDamage)) };
                for (std::size_t k = 0; k < std::size(kinds); ++k)
                    for (std::size_t n = 0; n < 4; ++n) Colour(out, std::string(kinds[k]) + "." + times[n], t->colorData[k][n]);
            } else if (auto* e = f->As<RE::EffectSetting>()) {
                auto& d = e->data;
                out = { Num("BaseCost", d.baseCost, 0, 100000), Num("TaperWeight", d.taperWeight, 0, 1000), Num("TaperCurve", d.taperCurve, 0, 1000), Num("TaperDuration", d.taperDuration, 0, 100000),
                        Num("SecondActorValueWeight", d.secondAVWeight, 0, 1000), Num("SkillUsageMultiplier", d.skillUsageMult, 0, 1000), Num("DualCastScale", d.dualCastScale, 0, 100),
                        Num("MinimumSkillLevel", d.minimumSkill, 0, 1000) };
            } else if (auto* m = f->As<RE::MagicItem>()) {
                if (auto* s = f->As<RE::SpellItem>()) {
                    out = { Num("BaseCost", s->data.costOverride, 0, 1000000), Num("ChargeTime", s->data.chargeTime, 0, 1000), Num("CastDuration", s->data.castDuration, 0, 1000), Num("Range", s->data.range, 0, 100000) };
                }
                for (std::uint32_t n = 0; n < m->effects.size(); ++n) {
                    if (!m->effects[n]) continue;
                    auto& x = m->effects[n]->effectItem;
                    const std::string at = std::format("Effects[{}].Data.", n);
                    out.push_back(Num(at + "Magnitude", x.magnitude, 0, 1000000));
                    out.push_back(Num(at + "Area", x.area, 0, 100000));
                    out.push_back(Num(at + "Duration", x.duration, 0, 10000000));
                }
            } else if (auto* p = f->As<RE::TESNPC>()) {
                auto& d = p->actorData;
                auto& k = p->playerSkills;
                out = { Num("Configuration.HealthOffset", d.healthOffset, -32768, 32767), Num("Configuration.MagickaOffset", d.magickaOffset, -32768, 32767), Num("Configuration.StaminaOffset", d.staminaOffset, -32768, 32767),
                        Num("Configuration.SpeedMultiplier", d.speedMult, 0, 1000), Num("PlayerSkills.Health", k.health, 0, 65535), Num("PlayerSkills.Magicka", k.magicka, 0, 65535), Num("PlayerSkills.Stamina", k.stamina, 0, 65535) };
                static constexpr const char* skills[] = { "OneHanded", "TwoHanded", "Archery", "Block", "Smithing", "HeavyArmor", "LightArmor", "Pickpocket", "Lockpicking", "Sneak", "Alchemy", "Speech",
                    "Alteration", "Conjuration", "Destruction", "Illusion", "Restoration", "Enchanting" };
                static_assert(std::size(skills) == RE::TESNPC::Skills::kTotal);
                for (std::size_t n = 0; n < std::size(skills); ++n) out.push_back(Num(std::format("PlayerSkills.SkillValues[{}]", skills[n]), k.values[n], 0, 255));
            }
            return out;
        }

        std::vector<Field> FieldsOf(RE::Setting* s) {
            switch (s->GetType()) {
                case RE::Setting::Type::kFloat: return { Num("Data", s->data.f, -1.0e9, 1.0e9) };
                case RE::Setting::Type::kSignedInteger: return { Num("Data", s->data.i, -2147483648.0, 2147483647.0) };
                case RE::Setting::Type::kUnsignedInteger: return { Num("Data", s->data.u, 0, 4294967295.0) };
                case RE::Setting::Type::kBool: return { { "Data", 0, 1, 0, [s]() { return s->data.b ? 1.0 : 0.0; }, [s](double v) { s->data.b = v != 0.0; }, "Data" } };
                default: return {};
            }
        }

        struct Target { RE::TESForm* form = nullptr; RE::Setting* setting = nullptr; std::string key, error; std::vector<Field> fields; };

        Target Find(const std::string& id) {
            Target t;
            if (id.size() > 2 && std::string_view("fiub").find(static_cast<char>(std::tolower(static_cast<unsigned char>(id[0])))) != std::string_view::npos && std::isalpha(static_cast<unsigned char>(id[1])))
                if (auto* all = RE::GameSettingCollection::GetSingleton()) t.setting = all->GetSetting(id.c_str());
            if (t.setting) {
                t.key = t.setting->GetName();
                t.fields = FieldsOf(t.setting);
                if (t.fields.empty()) t.error = id + " holds no number";
                return t;
            }
            try { t.form = RE::TESForm::LookupByID(Helpers::ParseFormId(id)); } catch (...) {}
            if (!t.form) { t.error = "No record with this FormID and no game setting with this name: " + id; return t; }
            t.key = std::format("{:08X}", t.form->GetFormID());
            if (t.form->IsDynamicForm()) { t.error = t.key + " was made in game and is kept in the save: not previewed"; return t; }
            if (t.form->GetFormID() == 0x7) { t.error = "The player's own record is kept in the save: not previewed"; return t; }
            t.fields = FieldsOf(t.form);
            if (t.fields.empty()) t.error = std::format("{} is a {}: weapons, armor, lights, weathers, magic effects, spells and other items with effects, people and game settings can be previewed", t.key, RE::FormTypeToString(t.form->GetFormType()));
            return t;
        }

        Field* Named(std::vector<Field>& all, const std::string& name) {
            for (auto& f : all) if (Lower(f.name) == Lower(name)) return &f;
            return nullptr;
        }

        double Neat(double v) { return std::stod(std::format("{:.7g}", v)); }

        // the change as housecarl_apply ops. A game setting is named by its EditorID: no plugin record is known here.
        json Ops(const Target& t, const json& original) {
            json ops = json::array();
            const std::string id = t.form ? Helpers::RecordName(t.form) : t.key;
            if (id.empty()) return ops;
            std::vector<std::string> colours;
            for (const auto& f : t.fields) {
                const auto was = original.find(f.name);
                if (was == original.end() || Neat(f.get()) == Neat(was->get<double>())) continue;
                std::string value, op = "Set";
                if (f.channel >= 0) {
                    if (std::find(colours.begin(), colours.end(), f.path) != colours.end()) continue;
                    colours.push_back(f.path);
                    int c[3]{};
                    for (const auto& o : t.fields) if (o.channel >= 0 && o.path == f.path) c[o.channel] = static_cast<int>(o.get());
                    value = std::format("{}, {}, {}, 0", c[0], c[1], c[2]);
                } else if (f.path == "Flags") {
                    value = f.name == "flicker" ? "Flicker" : "Pulse";
                    op = f.get() != 0.0 ? "Add" : "Remove";
                } else {
                    value = std::format("{}", Neat(f.get()));
                }
                json row = {{t.form ? "formid" : "editorid", id}, {"field_path", f.path}, {"op", op}, {"value", value}};
                if (f.path.ends_with(']')) {   // a value in a table is named by key, not by brackets, at the end of a path
                    const auto at = f.path.rfind('[');
                    row["field_path"] = f.path.substr(0, at);
                    row["key"] = f.path.substr(at + 1, f.path.size() - at - 2);
                }
                ops.push_back(std::move(row));
            }
            return ops;
        }

        // everything loaded that shows the record is made to look again
        void Refresh(const Target& t, json* said) {
            if (!t.form) return;
            if (t.form->Is(RE::FormType::Light)) {
                const auto n = RefEdit::RebuildRefsOf(t.form->GetFormID());
                if (said) (*said)["rebuiltLights"] = n;
            }
        }

        const char* Note(const Target& t) {
            if (!t.form) return "Some settings are read once at start or at a load: when nothing changes, that is why.";
            switch (t.form->GetFormType()) {
                case RE::FormType::Light: return "Every loaded light of this base was rebuilt; lights carried by people or built into meshes are not. A placed light may add its own offset: edit_ref lightRadius / lightFade changes just one.";
                case RE::FormType::Weather: return "Shows while this weather is on (set_weather). ENB can replace fog and colours with its own. The colours of the current hour are a mix of two times of day.";
                case RE::FormType::MagicEffect: return "A magic effect's base cost is worked into its spells' costs when the game loads; effects already running keep their old numbers.";
                case RE::FormType::NPC: return "People get it when they are made or loaded: load a save, or player.placeatme a new one; those already here keep their numbers. For health, magicka and stamina change PlayerSkills.*: the game works the offsets into them at start. A template gives its own numbers. A save made meanwhile holds the plugin's values.";
                case RE::FormType::Weapon: case RE::FormType::Armor: return "Gear already worn or in an inventory may show the old values until it is re-equipped or the menu reopens.";
                default: return "Effects already running keep their old numbers: cast or use it again. The cost shown for an auto-calculated spell does not follow.";
            }
        }
    }

    json Set(const std::string& id, const json& fields) {
        auto t = Find(id);
        if (!t.error.empty()) return {{"error", t.error}};
        if (!fields.is_object()) return {{"error", "fields must be a JSON object"}};
        const std::string kind = t.form ? std::string(RE::FormTypeToString(t.form->GetFormType())) : "game setting";
        if (fields.empty()) {   // what there is, with its values now
            json now;
            for (auto& f : t.fields) {
                if (f.channel < 0 || f.name == "red" || f.name == "green" || f.name == "blue") now[f.name] = Neat(f.get());
                else now[f.path].push_back(static_cast<int>(f.get()));
            }
            return {{"id", t.key}, {"type", kind}, {"fields", now}, {"note", "Nothing was changed. A colour takes [red, green, blue]."}};
        }
        // Check every field before writing any, so a call is applied whole or not at all.
        std::vector<std::pair<Field*, double>> todo;
        auto one = [&](const std::string& k, const json& v) -> std::string {
            Field* f = Named(t.fields, k);
            if (!f) {
                std::string names;
                std::size_t shown = 0;
                for (auto& o : t.fields) {
                    if (o.channel > 0) continue;
                    if (++shown > 40) { names += ", ..."; break; }
                    names += (names.empty() ? "" : ", ") + (o.channel == 0 && o.name != "red" ? o.path : o.name);
                }
                return std::format("'{}' is not a previewable field of a {}. Fields: {}", k, kind, names);
            }
            if (!v.is_number()) return std::format("'{}' must be a number", k);
            const double d = v.get<double>();
            if (!std::isfinite(d) || d < f->lo || d > f->hi) return std::format("'{}' = {} is outside {}..{}", k, d, f->lo, f->hi);
            if (f->decimals >= 0) {   // refuse what the field cannot hold instead of truncating it
                const double scaled = d * std::pow(10.0, f->decimals);
                if (std::fabs(scaled - std::round(scaled)) > 1e-6)
                    return f->decimals == 0 ? std::format("'{}' must be a whole number (got {})", k, d) : std::format("'{}' holds at most {} decimal places (got {})", k, f->decimals, d);
            }
            for (auto& o : todo) if (o.first == f) return std::format("'{}' is given twice", k);
            todo.emplace_back(f, d);
            return {};
        };
        for (const auto& [k, v] : fields.items()) {
            std::string wrong;
            if (v.is_array()) {
                if (v.size() != 3) return {{"error", std::format("'{}' takes [red, green, blue]", k)}};
                static constexpr const char* channels[] = { ".red", ".green", ".blue" };
                for (int i = 0; i < 3 && wrong.empty(); ++i) wrong = one(k + channels[i], v[i]);
            } else {
                wrong = one(!t.form && Lower(k) == "value" ? "Data" : k, v);
            }
            if (!wrong.empty()) return {{"error", wrong}};
        }
        const auto type = t.form ? t.form->GetFormType() : RE::FormType::None;
        auto& p = g_previews.try_emplace(t.key, Preview{ type, json::object() }).first->second;
        if (p.type != type) p = Preview{ type, json::object() };   // the ID now names another record
        json before, now;
        for (auto& [f, d] : todo) {
            const double was = f->get();
            before[f->name] = Neat(was);
            if (!p.fields.contains(f->name)) p.fields[f->name] = was;   // each field's value before its FIRST preview
            f->set(d);
            now[f->name] = Neat(f->get());
        }
        json original;
        for (auto& [k, v] : p.fields.items()) original[k] = Neat(v.get<double>());
        json r = {{"id", t.key}, {"type", kind}, {"before", before}, {"now", now}, {"original", original}, {"patchOps", Ops(t, p.fields)},
                  {"note", std::string("Session only: gone after a relaunch, and revert_record_preview puts back what the changed fields held first. ") + Note(t)}};
        for (const auto& [k, v] : p.fields.items())
            if (k.starts_with("Effects[")) { r["saves"] = "an effect cast while this is on keeps the previewed strength and time, also in a save: test saves only"; break; }
        Refresh(t, &r);
        if (t.form) r["editorId"] = Helpers::EditorId(t.form);
        return r;
    }

    json Revert(const std::string& id) {
        json reverted = json::array(), notReverted = json::array();
        // write back only the fields this session previewed, only into a record of the same type, and
        // keep the entry (reported) when the record cannot be found or the ID now names another type, so nothing is lost.
        auto one = [&](const std::string& key, const Preview& p) -> bool {
            auto t = Find(key);
            if (!t.error.empty()) { notReverted.push_back({{"id", key}, {"why", t.error + "; kept, try again later"}}); return false; }
            if ((t.form ? t.form->GetFormType() : RE::FormType::None) != p.type) {
                notReverted.push_back({{"id", key}, {"why", "the ID now names a different record type; kept"}});
                return false;
            }
            for (const auto& [k, v] : p.fields.items()) if (auto* f = Named(t.fields, k)) f->set(v.get<double>());
            Refresh(t, nullptr);
            reverted.push_back(key);
            return true;
        };
        if (Lower(id) == "all") {
            for (auto it = g_previews.begin(); it != g_previews.end();) it = one(it->first, it->second) ? g_previews.erase(it) : std::next(it);
        } else {
            const auto t = Find(id);
            const auto it = g_previews.find(t.key);
            if (it == g_previews.end()) return {{"error", id + " has no preview to revert ('all' reverts every one)"}};
            if (one(it->first, it->second)) g_previews.erase(it);
        }
        return {{"reverted", reverted}, {"notReverted", notReverted}, {"stillPreviewed", g_previews.size()}};
    }

    void OnSave() {
        // a person's record goes into the save once the game itself has changed it, so our numbers must not be there then
        std::map<std::string, json> ours;
        for (auto& [key, p] : g_previews) {
            if (p.type != RE::FormType::NPC) continue;
            auto t = Find(key);
            if (!t.error.empty()) continue;
            for (const auto& [k, v] : p.fields.items())
                if (auto* f = Named(t.fields, k)) { ours[key][k] = f->get(); f->set(v.get<double>()); }
        }
        if (ours.empty()) return;
        TaskQueue::Post([ours]() {
            for (auto& [key, values] : ours) {
                if (!g_previews.contains(key)) continue;   // reverted meanwhile
                auto t = Find(key);
                if (t.error.empty()) for (const auto& [k, v] : values.items()) if (auto* f = Named(t.fields, k)) f->set(v.get<double>());
            }
        });
    }
}
