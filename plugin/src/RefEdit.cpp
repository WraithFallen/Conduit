#include "RefEdit.h"
#include "Helpers.h"
#include "TaskQueue.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <process.h>
#include <unordered_set>
#include <vector>

// TESObjectREFR::MoveTo_Impl moves a ref and rebuilds its 3D and collision; SetScale only rescales the node, so it runs first.
// The change marks this leaves are taken off again (TESForm::RemoveChange).

namespace Conduit { std::uint64_t ProcessStart(); }   // TaskQueue.cpp
namespace Conduit::RefEdit {
    namespace {
        constexpr float kDeg = 57.29578f;
        constexpr std::uint32_t kMarks[] = { 0x1, 0x2, 0x4, 0x8, 0x10, 0x80 };  // flags, moved, havok-moved, cell, scale, base

        // A placed light's own offsets, added to its base light's values: ExtraRadius (XRDS) and ExtraLightData (XLIG)
        struct LightExtra {
            bool hasRadius = false, hasData = false;
            float radius = 0.0f, fov = 0.0f, fade = 0.0f, endCap = 0.0f, bias = 1.0f;   // the engine uses bias 1 when XLIG is absent
            bool operator==(const LightExtra&) const = default;
        };
        struct State { RE::NiPoint3 pos, rot; float scale = 1.0f; RE::FormID base = 0; LightExtra light; };
        struct Entry { State before, after; std::uint32_t hadMarks = 0; std::string record, base; RE::FormID cell = 0; bool byGame = false; };  // names for the patch; cell it stood in; the game changed it meanwhile
        std::map<RE::FormID, Entry> g_edits;   // game thread only
        bool g_loaded = false;

        std::string Hex(RE::FormID id) { return std::format("{:08X}", id); }

        json Vec(const RE::NiPoint3& p, float k = 1.0f) {
            auto r = [k](float v) { return std::round(static_cast<double>(v) * k * 1000.0) / 1000.0; };
            return { r(p.x), r(p.y), r(p.z) };
        }

        json StateJson(const State& s) {
            json o = {{"pos", Vec(s.pos)}, {"rotDeg", Vec(s.rot, kDeg)}, {"scale", std::round(s.scale * 100.0) / 100.0}, {"baseId", Hex(s.base)}};
            if (auto* l = RE::TESForm::LookupByID<RE::TESObjectLIGH>(s.base)) {   // what the light ends up with, base + own offset
                o["lightRadius"] = std::round((l->data.radius + s.light.radius) * 100.0) / 100.0;
                o["lightFade"] = std::round((l->fade + s.light.fade) * 1000.0) / 1000.0;
            }
            return o;
        }

        // full precision, for the file
        json Raw(const State& s) { return { s.pos.x, s.pos.y, s.pos.z, s.rot.x, s.rot.y, s.rot.z, s.scale, s.base,
                                             s.light.hasRadius, s.light.radius, s.light.hasData, s.light.fov, s.light.fade, s.light.endCap, s.light.bias }; }
        State FromRaw(const json& j) {
            State s;
            s.pos = { j[0].get<float>(), j[1].get<float>(), j[2].get<float>() };
            s.rot = { j[3].get<float>(), j[4].get<float>(), j[5].get<float>() };
            s.scale = j[6].get<float>();
            s.base = j[7].get<RE::FormID>();
            if (j.size() >= 15)
                s.light = { j[8].get<bool>(), j[10].get<bool>(), j[9].get<float>(), j[11].get<float>(), j[12].get<float>(), j[13].get<float>(), j[14].get<float>() };
            return s;
        }

        State Read(RE::TESObjectREFR* ref) {
            // refScale, not GetScale(): GetScale multiplies in an NPC base's own scale
            State s{ ref->GetPosition(), ref->GetAngle(), ref->GetReferenceRuntimeData().refScale / 100.0f,
                     ref->GetBaseObject() ? ref->GetBaseObject()->GetFormID() : 0, {} };
            if (ref->GetBaseObject() && ref->GetBaseObject()->Is(RE::FormType::Light)) {
                if (auto* r = ref->extraList.GetByType<RE::ExtraRadius>()) { s.light.hasRadius = true; s.light.radius = r->radius; }
                if (auto* d = ref->extraList.GetByType<RE::ExtraLightData>()) {
                    s.light.hasData = true;
                    s.light.fov = d->data.fov;
                    s.light.fade = d->data.fade;
                    s.light.endCap = d->data.endDistanceCap;
                    s.light.bias = d->data.shadowDepthBias;
                }
            }
            return s;
        }

        void WriteLight(RE::TESObjectREFR* ref, const LightExtra& l) {
            auto* r = ref->extraList.GetByType<RE::ExtraRadius>();
            if (l.hasRadius && !r) {
                r = static_cast<RE::ExtraRadius*>(RE::BSExtraData::Create(sizeof(RE::ExtraRadius), RE::VTABLE_ExtraRadius[0].address()));
                ref->extraList.Add(r);
            }
            if (l.hasRadius) r->radius = l.radius;
            else if (r) ref->extraList.RemoveByType(RE::ExtraDataType::kRadius);
            auto* d = ref->extraList.GetByType<RE::ExtraLightData>();
            if (l.hasData && !d) {
                d = static_cast<RE::ExtraLightData*>(RE::BSExtraData::Create(sizeof(RE::ExtraLightData), RE::VTABLE_ExtraLightData[0].address()));
                ref->extraList.Add(d);
            }
            if (l.hasData) {
                d->data.fov = l.fov;
                d->data.fade = l.fade;
                d->data.endDistanceCap = l.endCap;
                d->data.shadowDepthBias = l.bias;
            } else if (d) ref->extraList.RemoveByType(RE::ExtraDataType::kLightData);
        }

        bool Same(const State& a, const State& b) {
            return a.pos.GetDistance(b.pos) < 0.01f && a.rot.GetDistance(b.rot) < 0.0005f && std::fabs(a.scale - b.scale) < 0.006f && a.base == b.base && a.light == b.light;
        }

        // Same() forgives 0.01 units and 0.03 degrees, so a revert judged by it could call a small leftover done
        bool Exact(const State& a, const State& b) {
            return a.pos.GetDistance(b.pos) < 0.0005f && a.rot.GetDistance(b.rot) < 0.00001f && std::fabs(a.scale - b.scale) < 0.004f && a.base == b.base && a.light == b.light;
        }

        std::filesystem::path File() {
            auto dir = SKSE::log::log_directory();
            return dir ? *dir / "Vahlok_ConduitRefEdits.json" : std::filesystem::path{};
        }

        RE::TESObjectREFR* Lookup(RE::FormID id) {
            auto* f = RE::TESForm::LookupByID(id);
            return f && Helpers::FormReadable(f) ? f->As<RE::TESObjectREFR>() : nullptr;
        }

        // The edit as housecarl_apply ops, changed fields only; floats print shortest round-trip, angles stay radians
        json PatchOps(const Entry& e) {
            json ops = json::array();
            if (e.record.empty()) return ops;
            auto add = [&](const char* path, std::string v) { ops.push_back({{"formid", e.record}, {"field_path", path}, {"value", std::move(v)}}); };
            auto vec = [](const RE::NiPoint3& p) { return std::format("{}, {}, {}", p.x, p.y, p.z); };
            if (e.after.pos != e.before.pos) add("Placement.Position", vec(e.after.pos));
            if (e.after.rot != e.before.rot) add("Placement.Rotation", vec(e.after.rot));
            if (std::fabs(e.after.scale - e.before.scale) > 0.004f) add("Scale", std::format("{:.2f}", e.after.scale));
            if (e.after.base != e.before.base && !e.base.empty()) add("Base", e.base);
            const auto &a = e.after.light, &b = e.before.light;
            if (a.hasRadius && (!b.hasRadius || a.radius != b.radius)) add("Radius", std::format("{}", a.radius));
            if (a.hasData && (!b.hasData || a.fade != b.fade)) add("LightData.FadeOffset", std::format("{}", a.fade));
            if (a.hasData && !b.hasData) add("LightData.ShadowDepthBias", "1");   // a new XLIG would otherwise hold 0
            return ops;
        }

        std::uint32_t Marks(RE::TESObjectREFR* ref);
        State GameState(const Entry& e, RE::TESObjectREFR* ref, std::uint32_t marks, const State& now);
        std::uint32_t OurMarks(const Entry& e, std::uint32_t marks, const State& game, RE::FormID cell);
        RE::FormID CellId(RE::TESObjectREFR* ref);
        void Unmark(RE::TESObjectREFR* ref, std::uint32_t bits);

        json Row(RE::FormID id, const Entry& e) {
            json o = {{"refId", Hex(id)}, {"before", StateJson(e.before)}, {"after", StateJson(e.after)}, {"record", e.record}, {"patchOps", PatchOps(e)}};
            auto* ref = Lookup(id);
            if (!ref) {
                o["state"] = "not loaded";
                return o;
            }
            if (auto* w = ref->GetFile(-1)) o["lastChangedBy"] = std::string(w->GetFilename());   // whose copy the patch overrides
            if (auto* b = ref->GetBaseObject()) o["editorId"] = Helpers::EditorId(b);
            if (auto* c = ref->GetParentCell()) o["cellId"] = Hex(c->GetFormID());
            const auto now = Read(ref);
            if (Same(now, e.after)) o["state"] = "live";
            else if (Same(now, e.before)) o["state"] = "back at the original (its cell was unloaded): use reapply";
            else { o["state"] = "changed since"; o["now"] = StateJson(now); }
            const auto marks = Marks(ref);
            const State game = GameState(e, ref, marks, now);
            if (e.byGame || !Exact(game, e.before)) o["changedByGame"] = StateJson(game);   // what a save holds and a revert leaves
            if (ref->IsDisabled()) o["disabled"] = true;
            if (const auto m = marks & ~e.hadMarks) {   // change marks added since the edit; those not ours go into a save
                o["marksAdded"] = m;
                if (const auto theirs = m & ~OurMarks(e, m, game, CellId(ref))) o["marksByGame"] = theirs;
            }
            return o;
        }

        // Windows reuses process ids, so the start time goes with it

        // A reload_logic or a crash must not lose the list: it lives in a file, trusted only for this same process.
        void Store() {
            const auto path = File();
            if (path.empty()) return;
            json j = {{"pid", _getpid()}, {"started", ProcessStart()}, {"edits", json::array()}};
            for (const auto& [id, e] : g_edits) {
                json row = Row(id, e);
                row["raw"] = {{"id", id}, {"before", Raw(e.before)}, {"after", Raw(e.after)}, {"hadMarks", e.hadMarks}, {"base", e.base}, {"cell", e.cell}};
                j["edits"].push_back(std::move(row));
            }
            std::ofstream(path, std::ios::trunc) << j.dump(1, ' ', false, json::error_handler_t::replace);
        }

        void LoadOnce() {
            if (std::exchange(g_loaded, true)) return;
            const auto path = File();
            std::error_code ec;
            if (path.empty() || !std::filesystem::exists(path, ec)) return;
            try {
                std::ifstream in(path);
                const auto j = json::parse(in);
                in.close();
                if (j.at("pid") == _getpid() && j.value("started", 0ull) == ProcessStart()) {
                    for (const auto& r : j.at("edits")) {
                        const auto& w = r.at("raw");
                        g_edits[w.at("id").get<RE::FormID>()] = { FromRaw(w.at("before")), FromRaw(w.at("after")), w.at("hadMarks").get<std::uint32_t>(),
                            r.value("record", ""), w.value("base", ""), w.value("cell", 0u) };
                    }
                } else if (!j.at("edits").empty()) {
                    auto prev = path;
                    prev.replace_extension(".previous.json");   // the last session's list stays readable
                    std::filesystem::rename(path, prev, ec);
                }
            } catch (const std::exception& e) {
                SKSE::log::warn("ref edits file unreadable: {}", e.what());
            }
        }

        std::uint32_t Marks(RE::TESObjectREFR* ref) {
            auto* sl = RE::BGSSaveLoadGame::GetSingleton();
            std::uint32_t m = 0;
            for (auto bit : kMarks)
                if (sl && sl->GetChange(ref, bit)) m |= bit;
            return m;
        }

        RE::FormID CellId(RE::TESObjectREFR* ref) { return ref->GetParentCell() ? ref->GetParentCell()->GetFormID() : 0; }

        // x, y, z, then the three angles
        float& Axis(State& s, int i) { return i < 3 ? (&s.pos.x)[i] : (&s.rot.x)[i - 3]; }
        float Axis(const State& s, int i) { return i < 3 ? (&s.pos.x)[i] : (&s.rot.x)[i - 3]; }
        bool Off(float a, float b, int i) { return std::fabs(a - b) > (i < 3 ? 0.0f : 0.000001f); }

        // `mine` is what a preview wrote over `orig`: a member still holding it goes back, any other keeps what it has now
        LightExtra LightWithout(const LightExtra& orig, const LightExtra& mine, const LightExtra& now) {
            LightExtra g = now;
            if (now.hasRadius == mine.hasRadius && now.radius == mine.radius) { g.hasRadius = orig.hasRadius; g.radius = orig.radius; }
            bool own = false;   // did the game write any member of the light data?
            auto pick = [&own](float& out, float o, float m, float n) { if (n == m) out = o; else own = true; };
            pick(g.fov, orig.fov, mine.fov, now.fov);
            pick(g.fade, orig.fade, mine.fade, now.fade);
            pick(g.endCap, orig.endCap, mine.endCap, now.endCap);
            pick(g.bias, orig.bias, mine.bias, now.bias);
            if (now.hasData == mine.hasData) g.hasData = orig.hasData || own;
            return g;
        }

        // The ref as the game alone would have it. Each value stands for itself: one the preview never touched is always the
        // game's, one that still holds the preview's number goes back to the original, and one that holds a third number is the
        // game's when it wrote the place (0x2, another cell). Without that sign it is a loose item settling from our own move,
        // which takes the whole place back. Only a write of exactly the preview's number cannot be told from the preview.
        State GameState(const Entry& e, RE::TESObjectREFR* ref, std::uint32_t marks, const State& now) {
            State g = now;
            const auto cell = CellId(ref);
            const bool elsewhere = cell && e.cell && cell != e.cell;
            const bool wrote = (marks & ~e.hadMarks & 0x2) || ((e.hadMarks & 0x2) && !(marks & ~e.hadMarks & 0x4));
            bool touched = false;
            for (int i = 0; i < 6; ++i) touched |= Off(Axis(e.after, i), Axis(e.before, i), i);
            if (touched && !wrote && !elsewhere) {
                g.pos = e.before.pos;
                g.rot = e.before.rot;
            } else {
                for (int i = 0; i < 6; ++i)
                    if (!(elsewhere && i < 3) && Off(Axis(e.after, i), Axis(e.before, i), i) && !Off(Axis(now, i), Axis(e.after, i), i)) Axis(g, i) = Axis(e.before, i);
            }
            if (std::fabs(now.scale - e.after.scale) < 0.004f) g.scale = e.before.scale;
            if (now.base == e.after.base) {
                g.base = e.before.base;
                g.light = LightWithout(e.before.light, e.after.light, now.light);
            }
            return g;
        }

        // New marks with nothing of the game's behind them. Flags (0x1: disabled...) are never ours: Apply takes its own off at once
        std::uint32_t OurMarks(const Entry& e, std::uint32_t marks, const State& game, RE::FormID cell) {
            std::uint32_t ours = 0;
            bool moved = cell && e.cell && cell != e.cell;
            for (int i = 0; i < 6; ++i) moved |= Off(Axis(game, i), Axis(e.before, i), i);
            if (!moved) ours |= 0x2 | 0x4 | 0x8;
            if (std::fabs(game.scale - e.before.scale) < 0.004f) ours |= 0x10;
            if (game.base == e.before.base) ours |= 0x80;
            return marks & ours & ~e.hadMarks;
        }

        // Takes our marks off and gives every value the game has changed to the game: it becomes the original, and the preview
        // no longer covers it, so a later game write of the old preview number is not mistaken for ours. e.before is then the game state.
        void Observe(Entry& e, RE::TESObjectREFR* ref, const State& now) {
            const auto marks = Marks(ref);
            const auto cell = CellId(ref);
            const State g = GameState(e, ref, marks, now);
            const auto ours = OurMarks(e, marks, g, cell);
            Unmark(ref, ours);
            if (marks & ~e.hadMarks) SKSE::log::info("ref edit {:08X}: marks {:X} added since, {:X} of them ours", ref->GetFormID(), marks & ~e.hadMarks, ours);
            for (int i = 0; i < 6; ++i)
                if (Off(Axis(g, i), Axis(e.before, i), i)) { Axis(e.before, i) = Axis(e.after, i) = Axis(g, i); e.byGame = true; }
            if (std::fabs(g.scale - e.before.scale) >= 0.004f) { e.before.scale = e.after.scale = g.scale; e.byGame = true; }
            if (g.base != e.before.base) { e.before.base = e.after.base = g.base; e.before.light = e.after.light = g.light; e.byGame = true; }
            else if (!(g.light == e.before.light)) {
                const LightExtra old = e.before.light;
                auto keep = [](float gv, float ov, float& a) { if (gv != ov) a = gv; };
                if (g.light.hasRadius != old.hasRadius || g.light.radius != old.radius) { e.after.light.hasRadius = g.light.hasRadius; e.after.light.radius = g.light.radius; }
                keep(g.light.fov, old.fov, e.after.light.fov);
                keep(g.light.fade, old.fade, e.after.light.fade);
                keep(g.light.endCap, old.endCap, e.after.light.endCap);
                keep(g.light.bias, old.bias, e.after.light.bias);
                e.after.light.hasData |= g.light.hasData;
                e.before.light = g.light;
                e.byGame = true;
            }
            e.hadMarks = marks & ~ours;
            if (cell) e.cell = cell;
        }

        // The fields only: no engine move, no marks, no 3D
        void WriteRaw(RE::TESObjectREFR* ref, const State& s) {
            ref->data.location = s.pos;
            ref->data.angle = s.rot;
            ref->GetReferenceRuntimeData().refScale = static_cast<std::uint16_t>(std::lround(s.scale * 100.0f));
            if (ref->GetBaseObject() && ref->GetBaseObject()->GetFormID() != s.base)
                if (auto* b = RE::TESForm::LookupByID<RE::TESBoundObject>(s.base)) ref->data.objectReference = b;
            if (ref->GetBaseObject() && ref->GetBaseObject()->Is(RE::FormType::Light)) WriteLight(ref, s.light);
        }

        // During a save the edited refs hold their game state; the picture never changes. The preview returns with the next task.
        struct Held { State shown, saved; };
        std::map<RE::FormID, Held> g_held;   // game thread only
        void Resume() {
            for (const auto& [id, h] : g_held)
                if (auto* ref = Lookup(id)) {   // value by value: one written in between stays
                    const State now = Read(ref);
                    State back = now;
                    for (int i = 0; i < 6; ++i)
                        if (!Off(Axis(now, i), Axis(h.saved, i), i)) Axis(back, i) = Axis(h.shown, i);
                    if (now.scale == h.saved.scale) back.scale = h.shown.scale;
                    if (now.base == h.saved.base) back.base = h.shown.base;
                    if (now.light == h.saved.light) back.light = h.shown.light;
                    WriteRaw(ref, back);
                }
            g_held.clear();
        }

        void Unmark(RE::TESObjectREFR* ref, std::uint32_t bits) {
            if (!bits) return;
            ref->RemoveChange(bits);
            if (bits & 0x2)   // as in Strip: else a later real move is not marked
                if (auto* d = ref->loadedData) d->flags &= static_cast<std::uint16_t>(~0x10);
        }

        // Takes off every mark that is not in `had`
        void Strip(RE::TESObjectREFR* ref, std::uint32_t had) {
            std::uint32_t drop = 0;
            for (auto bit : kMarks) drop |= bit;
            drop &= ~had;
            if (const auto now = Marks(ref) & drop) ref->RemoveChange(now);
            // SetPosition / SetAngle skip marking a ref whose loaded data already says "marked"; clear that too, or a real
            // later move by the game would not be saved
            if (!(had & 0x2))
                if (auto* d = ref->loadedData) d->flags &= static_cast<std::uint16_t>(~0x10);
        }

        // Leaves the ref's marks as they were just before the call, so one the game made earlier survives
        void Apply(RE::TESObjectREFR* ref, const State& s) {
            const auto had = Marks(ref);
            if (!ref->GetParentCell() || !ref->Get3D()) {   // nothing drawn to rebuild, and MoveTo skips the angle in a detached cell
                if (ref->GetBaseObject() && ref->GetBaseObject()->GetFormID() != s.base)   // sets the destructible flag too
                    if (auto* b = RE::TESForm::LookupByID<RE::TESBoundObject>(s.base)) ref->SetObjectReference(b);
                WriteRaw(ref, s);
                if (ref->loadedData) ref->loadedData->cachedRadius = -1.0f;
                Strip(ref, had);
                return;
            }
            if (ref->GetBaseObject() && ref->GetBaseObject()->GetFormID() != s.base) {
                if (auto* b = RE::TESForm::LookupByID<RE::TESBoundObject>(s.base)) ref->SetObjectReference(b);
            }
            if (std::fabs(ref->GetReferenceRuntimeData().refScale / 100.0f - s.scale) > 0.004f) {
                static REL::Relocation<void (*)(RE::TESObjectREFR*, float)> setScale{ REL::ID(19665) };
                setScale(ref, s.scale);
            }
            if (ref->GetBaseObject() && ref->GetBaseObject()->Is(RE::FormType::Light)) {
                WriteLight(ref, s.light);
                if (ref->loadedData) ref->loadedData->cachedRadius = -1.0f;   // else the rebuilt light keeps the old reach
            }
            static REL::Relocation<void (*)(RE::TESObjectREFR*, const RE::ObjectRefHandle&, RE::TESObjectCELL*, RE::TESWorldSpace*, const RE::NiPoint3&, const RE::NiPoint3&)> moveTo{ REL::ID(56626) };
            const RE::ObjectRefHandle none;
            moveTo(ref, none, ref->GetParentCell(), ref->GetWorldspace(), s.pos, s.rot);
            Strip(ref, had);
        }

        std::optional<RE::NiPoint3> Point(const json& p, const char* key) {
            if (!p.contains(key) || p[key].is_null()) return std::nullopt;
            const auto& v = p[key];
            if (!v.is_array() || v.size() != 3) throw std::invalid_argument(std::string(key) + " must be [x, y, z]");
            RE::NiPoint3 out{ v[0].get<float>(), v[1].get<float>(), v[2].get<float>() };
            if (!std::isfinite(out.x) || !std::isfinite(out.y) || !std::isfinite(out.z)) throw std::invalid_argument(std::string(key) + " is not finite");
            return out;
        }

        // How far the object's box bottom is above (+) or inside (-) the surface under it: a ray down from the middle of
        // the box decides; four around it are listed, so uneven ground or a neighbour shows. (Highest-of-five put a bar stool
        // on the counter beside it,.) The object's own collision is skipped.
        json Gap(RE::TESObjectREFR* ref, std::optional<float>& gap) {
            auto* root = ref->Get3D();
            auto* b = ref->GetBaseObject();
            auto* cell = ref->GetParentCell();
            auto* world = cell ? cell->GetbhkWorld() : nullptr;
            if (!root || !b || !world) return {{"error", "the object or its cell's physics is not loaded"}};
            const auto& bd = b->boundData;
            if (bd.boundMax.x <= bd.boundMin.x || bd.boundMax.z <= bd.boundMin.z) return {{"error", "the base object has no bounds (OBND), so its bottom is unknown"}};
            const float s = root->world.scale;
            float bottom = 1e9f, top = -1e9f;
            RE::NiPoint3 mid{};
            for (int i = 0; i < 8; ++i) {
                const RE::NiPoint3 c{ float(i & 1 ? bd.boundMax.x : bd.boundMin.x), float(i & 2 ? bd.boundMax.y : bd.boundMin.y),
                                      float(i & 4 ? bd.boundMax.z : bd.boundMin.z) };
                const auto w = root->world.translate + root->world.rotate * (c * s);
                bottom = std::min(bottom, w.z);
                top = std::max(top, w.z);
                mid += w * 0.125f;
            }
            const float k = RE::bhkWorld::GetWorldScale();
            const float hx = (bd.boundMax.x - bd.boundMin.x) * 0.3f, hy = (bd.boundMax.y - bd.boundMin.y) * 0.3f;
            const RE::NiPoint3 offs[] = { { 0, 0, 0 }, { hx, hy, 0 }, { -hx, hy, 0 }, { hx, -hy, 0 }, { -hx, -hy, 0 } };
            std::optional<float> surface;   // the centre ray's, or the first other ray's when the centre finds nothing
            json around = json::array();
            RE::FormID on = 0;
            RE::BSReadLockGuard lock(world->worldLock);
            for (const auto& o : offs) {
                auto from = mid + root->world.rotate * (o * s);
                from.z = (bottom + top) * 0.5f;
                const float endZ = bottom - 4096.0f;
                for (int tries = 0; tries < 12 && from.z > endZ; ++tries) {
                    RE::bhkPickData pick;
                    pick.rayInput.from.quad = _mm_setr_ps(from.x * k, from.y * k, from.z * k, 0.0f);
                    pick.rayInput.to.quad = _mm_setr_ps(from.x * k, from.y * k, endZ * k, 0.0f);
                    pick.rayInput.filterInfo = static_cast<std::uint32_t>(RE::COL_LAYER::kClutter);
                    if (!world->PickObject(pick) || !pick.rayOutput.HasHit()) break;
                    const float z = from.z + (endZ - from.z) * pick.rayOutput.hitFraction;
                    auto* hit = RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable);
                    if (hit == ref) {
                        from.z = z - 1.0f;
                        continue;
                    }
                    around.push_back(std::round((bottom - z) * 100.0) / 100.0);
                    if (!surface) {
                        surface = z;
                        on = hit ? hit->GetFormID() : 0;
                    }
                    break;
                }
            }
            if (!surface) return {{"error", "no surface with collision within 4096 units below"}};
            gap = bottom - *surface;
            return {{"gap", std::round(*gap * 100.0) / 100.0}, {"surface", on ? Hex(on) : std::string("landscape or unknown")},
                    {"gapsCentreThenCorners", std::move(around)}};
        }

        // Swaps stay between record types that only differ in their model
        bool Swappable(RE::FormType t) {
            return t == RE::FormType::Static || t == RE::FormType::MovableStatic || t == RE::FormType::Tree || t == RE::FormType::Grass;
        }

        int CellCoord(float v) { return static_cast<int>(std::floor(v / 4096.0f)); }
    }

    json Edit(const std::string& refId, const json& p) {
        LoadOnce();
        Resume();
        RE::TESObjectREFR* ref = nullptr;
        try { ref = Lookup(Helpers::ParseFormId(refId)); } catch (...) {}
        if (!ref) return {{"error", "Reference not found: " + refId}};
        const auto id = ref->GetFormID();
        auto* base = ref->GetBaseObject();
        if (!base) return {{"error", "The reference has no base object"}};
        if (ref->As<RE::Actor>()) return {{"error", "Actors are not placed objects: use move_actor_to"}};
        if (ref->IsDeleted() || ref->IsDisabled()) return {{"error", "The reference is disabled or deleted"}};
        if (!ref->GetParentCell() || !ref->Get3D()) return {{"error", "The reference is not loaded: go near it first"}};
        // not CanBeMoved (19670): that is Papyrus policy, it refuses statics, trees, flora and furniture by type; the move
        // itself has no such limit. Projectiles, hazards and the like have their own ref types.
        if (ref->GetFormType() != RE::FormType::Reference) return {{"error", "Not a normal placed reference"}};

        const State now = Read(ref);
        State to = now;
        json out;
        try {
            const auto pos = Point(p, "pos"), move = Point(p, "move"), rot = Point(p, "rot"), turn = Point(p, "turn");
            const bool drop = p.value("drop", false), dry = p.value("dryRun", false);
            const std::string frame = p.value("frame", "world"), swap = p.value("swapBase", "");
            const float scale = p.value("scale", 0.0f);
            if (pos && move) return {{"error", "Give pos or move, not both"}};
            if (rot && turn) return {{"error", "Give rot or turn, not both"}};
            if (frame != "world" && frame != "view") return {{"error", "frame must be 'world' or 'view'"}};
            if (drop && (pos || move || rot || turn || scale != 0.0f || !swap.empty() || p.value("lightRadius", -1.0f) >= 0.0f || p.value("lightFade", -1.0f) >= 0.0f))
                return {{"error", "drop works alone: the surface is looked for from where the object is now"}};
            if (pos) to.pos = *pos;
            if (move) {
                RE::NiPoint3 d = *move;
                if (frame == "view") {   // x = right, y = away from the player, z = up
                    const float h = RE::PlayerCharacter::GetSingleton()->GetAngleZ();
                    d = { move->x * std::cos(h) + move->y * std::sin(h), -move->x * std::sin(h) + move->y * std::cos(h), move->z };
                }
                to.pos = now.pos + d;
            }
            if (rot) to.rot = *rot / kDeg;
            if (turn) to.rot = now.rot + *turn / kDeg;
            if (scale != 0.0f) {
                if (scale < 0.01f || scale > 10.0f) return {{"error", "scale must be 0.01 to 10"}};
                to.scale = std::round(scale * 100.0f) / 100.0f;
            }
            const float lightRadius = p.value("lightRadius", -1.0f), lightFade = p.value("lightFade", -1.0f);
            if (lightRadius >= 0.0f || lightFade >= 0.0f) {
                auto* l = base->As<RE::TESObjectLIGH>();
                if (!l) return {{"error", "lightRadius / lightFade need a placed light"}};
                if (lightRadius >= 0.0f) {
                    if (lightRadius < 1.0f || lightRadius > 20000.0f) return {{"error", "lightRadius must be 1 to 20000"}};
                    to.light.hasRadius = true;
                    to.light.radius = lightRadius - static_cast<float>(l->data.radius);
                }
                if (lightFade >= 0.0f) {
                    if (lightFade > 100.0f) return {{"error", "lightFade must be 0 to 100"}};
                    to.light.hasData = true;
                    to.light.fade = lightFade - l->fade;
                }
            }
            if (!swap.empty()) {
                auto* nb = RE::TESForm::LookupByID<RE::TESBoundObject>(Helpers::ParseFormId(swap));
                if (!nb) return {{"error", "swapBase is not a base object: " + swap}};
                if (nb->GetFormType() != base->GetFormType() || !Swappable(base->GetFormType()))
                    return {{"error", std::format("swapBase works between two statics, movable statics or trees; this is {} -> {}",
                        RE::FormTypeToString(base->GetFormType()), RE::FormTypeToString(nb->GetFormType()))}};
                to.base = nb->GetFormID();
            }
            if (drop) {
                std::optional<float> gap;
                json g = Gap(ref, gap);
                if (!gap) return g;
                out["drop"] = std::move(g);
                to.pos.z -= *gap;
            }
            // a ref moved over a cell line belongs to another cell's record group, which a position patch cannot express
            if (!ref->GetParentCell()->IsInteriorCell() &&
                (CellCoord(to.pos.x) != CellCoord(now.pos.x) || CellCoord(to.pos.y) != CellCoord(now.pos.y)))
                return {{"error", "That crosses into another exterior cell: not supported"}, {"to", StateJson(to)}};

            const auto it = g_edits.find(id);
            // A second edit starts from what the game has made of the ref meanwhile, not from the first original
            Entry fresh{ now, to, Marks(ref) };
            if (it != g_edits.end()) {
                Observe(it->second, ref, now);
                fresh.before = it->second.before;
                fresh.hadMarks = it->second.hadMarks;
                fresh.byGame = it->second.byGame;
            }
            fresh.cell = CellId(ref);
            if (fresh.hadMarks & ~0x1u) out["inSave"] = "the save already stores changes to this reference; it keeps those, not the edit";
            if (Same(now, to)) {
                out["unchanged"] = true;
                out["now"] = StateJson(now);
                return out;
            }
            if (dry) {
                out["dryRun"] = true;
                out["now"] = StateJson(now);
                out["would"] = StateJson(to);
                return out;
            }
            auto& e = g_edits[id];
            e = fresh;
            e.after = to;
            Apply(ref, to);
            e.record = Helpers::RecordName(ref);
            e.base = Helpers::RecordName(ref->GetBaseObject());
            e.after = Read(ref);   // what the engine stored (scale is whole percents)
            const auto left = Marks(ref) & ~e.hadMarks;
            if (left) out["marksLeft"] = left;   // would reach a save; OnSave strips again
            out["edit"] = Row(id, e);
            if (base->Is(RE::FormType::Misc, RE::FormType::Weapon, RE::FormType::Armor, RE::FormType::Book, RE::FormType::Ingredient) ||
                base->Is(RE::FormType::AlchemyItem, RE::FormType::Ammo, RE::FormType::SoulGem, RE::FormType::KeyMaster))
                out["physics"] = "loose item: it may fall or roll after the move; ref_edits list shows where it is now";
            Store();
            return out;
        } catch (const std::exception& ex) {
            return {{"error", ex.what()}};
        }
    }

    json Edits(const std::string& action, const std::string& refId) {
        LoadOnce();
        Resume();
        std::optional<RE::FormID> only;
        if (!refId.empty() && refId != "all") {
            try { only = Helpers::ParseFormId(refId); } catch (...) { return {{"error", "Not a FormID: " + refId}}; }
            if (!g_edits.contains(*only)) return {{"error", "No live edit on " + refId}};
        }
        if (action == "list" || action.empty()) {
            json rows = json::array();
            for (const auto& [id, e] : g_edits)
                if (!only || *only == id) rows.push_back(Row(id, e));
            return {{"count", rows.size()}, {"edits", std::move(rows)}, {"file", File().string()}};
        }
        if (action != "revert" && action != "reapply") return {{"error", "action must be list, revert or reapply"}};
        const bool revert = action == "revert";
        json done = json::array(), skipped = json::array();
        for (auto it = g_edits.begin(); it != g_edits.end();) {
            const auto id = it->first;
            if (only && *only != id) { ++it; continue; }
            auto* ref = Lookup(id);
            if (!ref) {
                // an unloaded temporary ref is rebuilt from its plugin, so there is nothing left to put back
                skipped.push_back({{"refId", Hex(id)}, {"why", revert ? "not loaded: it comes back at its original place" : "not loaded: go near it first"}});
                it = revert ? g_edits.erase(it) : std::next(it);
                continue;
            }
            Entry& e = it->second;
            const State now = Read(ref);
            Observe(e, ref, now);
            const bool byGame = e.byGame;
            const State want = revert ? e.before : e.after;
            if (!Exact(now, want)) Apply(ref, want);
            const State got = Read(ref);
            json row = {{"refId", Hex(id)}, {"now", StateJson(got)}};
            if (byGame) row["note"] = "the game changed it since the edit; what it changed was left alone";
            if (!Exact(got, want)) {   // the engine did not take it: say so and keep the entry
                row["why"] = "the engine kept another state";
                skipped.push_back(std::move(row));
                ++it;
                continue;
            }
            done.push_back(std::move(row));
            it = revert ? g_edits.erase(it) : std::next(it);
        }
        Store();
        return {{revert ? "reverted" : "reapplied", std::move(done)}, {"skipped", std::move(skipped)}, {"remaining", g_edits.size()}};
    }

    int RebuildRefsOf(RE::FormID baseId) {
        auto* tes = RE::TES::GetSingleton();
        if (!tes) return 0;
        std::vector<RE::TESObjectREFR*> refs;   // collected first: a rebuild must not run under the cell's reference lock
        std::unordered_set<RE::FormID> seen;
        auto visit = [&](RE::TESObjectREFR* r) {
            if (r && Helpers::FormReadable(r) && r->GetBaseObject() && r->GetBaseObject()->GetFormID() == baseId &&
                r->GetFormType() == RE::FormType::Reference && !r->IsDisabled() && r->GetParentCell() && r->Get3D() && seen.insert(r->GetFormID()).second)
                refs.push_back(r);
            return RE::BSContainer::ForEachResult::kContinue;
        };
        auto walk = [&](RE::TESObjectCELL* c, bool attached) {
            if (c && Helpers::FormReadable(c) && (!attached || c->IsAttached())) c->ForEachReference(visit);
        };
        if (tes->interiorCell) walk(tes->interiorCell, false);
        else {
            if (auto* g = tes->gridCells)
                for (std::uint32_t x = 0; x < g->length; ++x)
                    for (std::uint32_t y = 0; y < g->length; ++y) walk(g->GetCell(x, y), true);
            if (auto* ws = tes->worldSpace; ws && Helpers::FormReadable(ws)) walk(ws->persistentCell, false);
        }
        LoadOnce();
        for (auto* r : refs) Apply(r, Read(r));
        return static_cast<int>(refs.size());
    }

    // Before a load: the game being left still owns the refs
    void OnLeaveGame() {
        LoadOnce();
        Resume();
        if (g_edits.empty()) return;
        // -style durability: the list is about to be cleared, so keep a readable copy of what was tried
        std::error_code ec;
        auto prev = File();
        prev.replace_extension(".previous.json");
        std::filesystem::copy_file(File(), prev, std::filesystem::copy_options::overwrite_existing, ec);
        const auto r = Edits("revert", "");
        SKSE::log::info("ref edits put back before leaving the game: {}", r.dump(-1, ' ', false, json::error_handler_t::replace));
        g_edits.clear();   // what could not be put back belongs to the game being left
        Store();
    }

    // The engine has already put every ref with change marks back to its plugin values when the main menu opens (seen in
    // game), so a value the old save had stored is left alone: writing `before` would carry it into a new game.
    // Without a mark `before` is the plugin's own value, and nobody else takes the preview off.
    void OnMainMenu() {
        LoadOnce();
        g_held.clear();
        if (g_edits.empty()) return;
        std::error_code ec;
        auto prev = File();
        prev.replace_extension(".previous.json");
        std::filesystem::copy_file(File(), prev, std::filesystem::copy_options::overwrite_existing, ec);
        int back = 0;
        for (const auto& [id, e] : g_edits) {
            auto* ref = Lookup(id);
            if (!ref) continue;
            const State now = Read(ref);
            State want = now;
            if (!(e.hadMarks & 0xE) && now.pos.GetDistance(e.after.pos) < 0.0005f) want.pos = e.before.pos;
            if (!(e.hadMarks & 0xE) && now.rot.GetDistance(e.after.rot) < 0.00001f) want.rot = e.before.rot;
            if (!(e.hadMarks & 0x10) && std::fabs(now.scale - e.after.scale) < 0.004f) want.scale = e.before.scale;
            if (!(e.hadMarks & 0x80) && now.base == e.after.base) want.base = e.before.base;
            if (now.base == e.after.base) want.light = LightWithout(e.before.light, e.after.light, now.light);
            if (Exact(now, want)) continue;
            Apply(ref, want);
            ++back;
        }
        SKSE::log::info("main menu: {} ref edits dropped, {} taken off refs still in memory", g_edits.size(), back);
        g_edits.clear();
        Store();
    }

    // SKSE sends this after the engine's reset and the main menu's own clean-up, so there is normally nothing left
    void OnNewGame() {
        LoadOnce();
        g_held.clear();
        if (g_edits.empty()) return;
        SKSE::log::warn("new game: {} ref edits of the last game dropped without a revert", g_edits.size());
        g_edits.clear();
        Store();
    }

    void OnSave() {
        LoadOnce();
        Resume();
        for (auto& [id, e] : g_edits) {
            auto* ref = Lookup(id);
            if (!ref) continue;
            const State now = Read(ref);
            Observe(e, ref, now);
            if (Exact(now, e.before)) continue;
            WriteRaw(ref, e.before);
            g_held[id] = { now, Read(ref) };
        }
        if (!g_held.empty()) TaskQueue::Post([] { Resume(); });
    }
}
