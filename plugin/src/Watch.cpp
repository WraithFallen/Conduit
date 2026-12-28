#include "Watch.h"
#include "Helpers.h"
#include "MenuControl.h"
#include "TaskQueue.h"
#include "TestScene.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// Watching from outside takes one call per value and misses whatever lasts under ~0.2 s (a stagger, a cooldown mark, an instant
// effect). Here the samples are taken behind the game's own input poll, once per frame, and the keys go out from the same place, so
// several can be held at once (block, then attack = a bash) and every time in the answer counts from the same moment.

namespace Conduit::Watch {
    using json = nlohmann::json;
    namespace {
        using namespace std::chrono_literals;
        using Clock = std::chrono::steady_clock;
        namespace Input = MenuControl::Input;

        json OnGame(std::function<json()> f) { return TaskQueue::RunOnGameThread(std::move(f)); }
        double Round(double v) { return std::round(v * 1000.0) / 1000.0; }
        std::string Hex(RE::FormID id) { return std::format("{:08X}", id); }
        std::string NameOf(const RE::TESForm* f) { return f && f->GetName() && f->GetName()[0] ? Helpers::Utf8(f->GetName()) : std::string(); }

        struct Press { Input::Key key; int at = 0, hold = 60; bool attack = false, down = false, done = false; };

        struct Value {
            std::string name;
            RE::ActorValue av = RE::ActorValue::kNone;
            float from = 0, last = 0, low = 0, high = 0;
            double lost = 0;                 // every fall added up; drops is the shown part of it
            json drops = json::array();
        };
        struct Variable { std::string name; bool known = false; double last = 0; json steps = json::array(); };
        struct Effect { std::string name, spell, spellId, by; int since = 0, until = -1; bool before = false; };

        struct Track {
            std::string label;
            RE::ActorHandle who;
            std::string name;
            std::vector<Value> values;
            std::vector<Variable> variables;
            std::map<std::pair<RE::FormID, std::uint16_t>, Effect> effects;
            json states = json::array();
            std::string state;
            RE::NiPoint3 place;
            std::map<RE::FormID, std::int32_t> items;
        };

        // the graph keeps a number and its kind apart and hands out the raw bits: a flag read as a float is a denormal
        bool Read(RE::Actor* a, const std::string& name, double& out) {
            const RE::BSFixedString n(name);
            float f = 0;
            if (!a->GetGraphVariableFloat(n, f)) return false;
            if (std::isfinite(f) && (f == 0.0f || std::fabs(f) > 1e-30f)) { out = std::round(f * 1000.0) / 1000.0; return true; }
            std::int32_t i = 0;
            if (!a->GetGraphVariableInt(n, i)) return false;
            out = i;
            return true;
        }

        std::string StateOf(RE::Actor* a) {
            std::string s;
            auto add = [&](const char* w) { s += (s.empty() ? "" : ", ") + std::string(w); };
            if (a->IsDead()) add("dead");
            if (a->IsInCombat()) add("in combat");
            if (a->IsInRagdollState()) add("ragdoll");
            else if (a->AsActorState()->GetKnockState() != RE::KNOCK_STATE_ENUM::kNormal) add("knocked down");
            if (a->IsBlocking()) add("blocking");
            return s.empty() ? "at ease" : s;
        }

        std::map<RE::FormID, std::int32_t> ItemsOf(RE::Actor* a) {
            std::map<RE::FormID, std::int32_t> m;
            for (auto& [obj, n] : a->GetInventoryCounts()) if (obj && n) m[obj->GetFormID()] = n;
            return m;
        }

        struct Session : RE::BSTEventSink<RE::InputEvent*>, RE::BSTEventSink<RE::TESHitEvent>, RE::BSTEventSink<RE::TESMagicEffectApplyEvent> {
            std::vector<Track> tracks;
            std::vector<Press> presses;
            std::mutex lock;              // script events can come from another thread than the samples
            Clock::time_point start;
            std::atomic<bool> on{ false };
            bool sending = false;
            int frames = 0;
            json hits = json::array(), applied = json::array();
            std::string stopped;
            int cut = 0;                      // things left out because a list was full
            int deadline = 0;                 // ms: from here on no key goes down and every held one comes up, whoever is still waiting
            int landsFrom = 0;                // ms: a hit before this is not the shot or spell being waited for
            std::atomic<bool> hitByPlayer{ false }, abandoned{ false };

            int Now() const { return static_cast<int>(std::chrono::duration<double, std::milli>(Clock::now() - start).count()); }
            Track* Of(const RE::TESObjectREFR* r) {
                for (auto& t : tracks) if (r && t.who.get().get() == r) return &t;
                return nullptr;
            }

            void Sample(bool first) {
                const int ms = first ? 0 : Now();
                for (auto& t : tracks) {
                    auto held = t.who.get();
                    auto* a = held.get();
                    if (!a) { if (t.state != "gone") { t.state = "gone"; t.states.push_back({ ms, "gone" }); } continue; }
                    for (auto& v : t.values) {
                        const float now = a->AsActorValueOwner()->GetActorValue(v.av);
                        if (first) { v.from = v.last = v.low = v.high = now; continue; }
                        if (now < v.last) v.lost += v.last - now;
                        if (v.last - now >= 0.05f) { if (v.drops.size() < 400) v.drops.push_back({ ms, Round(v.last - now) }); else ++cut; }
                        v.low = std::min(v.low, now);
                        v.high = std::max(v.high, now);
                        v.last = now;
                    }
                    for (auto& v : t.variables) {
                        double now = 0;
                        if (!Read(a, v.name, now)) continue;
                        if (v.known && now == v.last) continue;
                        v.known = true;
                        v.last = now;
                        if (v.steps.size() >= 40) ++cut;
                        else v.steps.push_back({ ms, now });
                    }
                    std::map<std::pair<RE::FormID, std::uint16_t>, bool> seen;
                    if (auto* list = a->AsMagicTarget()->GetActiveEffectList())
                        for (auto* e : *list) {
                            auto* base = e ? e->GetBaseObject() : nullptr;
                            if (!base || e->flags.any(RE::ActiveEffect::Flag::kInactive, RE::ActiveEffect::Flag::kDispelled)) continue;
                            const auto key = std::make_pair(base->GetFormID(), e->usUniqueID);
                            seen[key] = true;
                            if (auto had = t.effects.find(key); had != t.effects.end()) { had->second.until = -1; continue; }
                            Effect x;
                            x.name = NameOf(base);
                            x.spell = NameOf(e->spell);
                            x.spellId = e->spell ? Hex(e->spell->GetFormID()) : "";
                            if (auto by = e->GetCasterActor()) x.by = by->IsPlayerRef() ? "player" : Hex(by->GetFormID());
                            x.since = ms;
                            x.before = first;
                            t.effects.emplace(key, std::move(x));
                        }
                    for (auto& [key, e] : t.effects) if (e.until < 0 && !seen.contains(key)) e.until = ms;
                    if (auto s = StateOf(a); s != t.state) { t.state = s; if (t.states.size() < 16) t.states.push_back({ ms, s }); }
                    if (first) { t.place = a->GetPosition(); if (a->IsPlayerRef()) t.items = ItemsOf(a); }
                }
            }

            void Release() {
                for (auto& p : presses)
                    if (p.down) { Input::Send({ p.key }, 0.0f, std::max(0.03f, static_cast<float>(Now() - p.at) / 1000.0f)); p.down = false; p.done = true; }
            }

            void Keys() {
                const int ms = Now();
                for (auto& p : presses) {
                    if (p.done || ms < p.at) continue;
                    if (!p.down && (abandoned || ms >= deadline || ms - p.at > 700)) {   // a long hitch: this would be another test than the one asked for
                        p.done = true;
                        if (stopped.empty()) stopped = std::format("a key due at {} ms could not go down before {} ms and was left out", p.at, ms);
                        continue;
                    }
                    const float held = static_cast<float>(ms - p.at) / 1000.0f;
                    if (!p.down) {
                        p.at = ms;   // the real moment, so a late frame does not shorten the hold
                        const json r = Input::Send({ p.key }, 1.0f, 0.0f);
                        if (r.contains("error")) { stopped = r["error"].get<std::string>(); p.done = true; continue; }
                        p.down = true;
                    } else if (ms - p.at >= p.hold || abandoned || ms >= deadline) {
                        Input::Send({ p.key }, 0.0f, held);
                        p.down = false;
                        p.done = true;
                    } else {
                        Input::Send({ p.key }, 1.0f, std::max(held, 0.001f));
                    }
                }
            }

            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const*, RE::BSTEventSource<RE::InputEvent*>*) override {
                if (!on || sending) return RE::BSEventNotifyControl::kContinue;
                sending = true;
                if (auto why = Input::NotNow(); !why.empty()) {
                    if (stopped.empty()) stopped = why;
                    Release();
                    for (auto& p : presses) p.done = true;
                } else {
                    Keys();
                }
                {
                    std::lock_guard l(lock);
                    ++frames;
                    Sample(false);
                }
                sending = false;
                return RE::BSEventNotifyControl::kContinue;
            }

            RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* e, RE::BSTEventSource<RE::TESHitEvent>*) override {
                if (!on || !e || !e->target) return RE::BSEventNotifyControl::kContinue;
                std::lock_guard l(lock);
                auto* t = Of(e->target.get());
                if (!t) return RE::BSEventNotifyControl::kContinue;
                if (e->cause && e->cause->IsPlayerRef() && t->label != "player" && Now() >= landsFrom) hitByPlayer = true;
                if (hits.size() >= 200) { ++cut; return RE::BSEventNotifyControl::kContinue; }
                json h = {{"ms", Now()}, {"on", t->label}};
                if (e->cause) h["by"] = e->cause->IsPlayerRef() ? std::string("player") : Hex(e->cause->GetFormID());
                if (auto* s = e->source ? RE::TESForm::LookupByID(e->source) : nullptr) h["with"] = NameOf(s).empty() ? Hex(e->source) : NameOf(s);
                using F = RE::TESHitEvent::Flag;
                std::string kind;
                auto add = [&](F f, const char* w) { if (e->flags.any(f)) kind += (kind.empty() ? "" : ", ") + std::string(w); };
                add(F::kPowerAttack, "power"); add(F::kSneakAttack, "sneak"); add(F::kBashAttack, "bash"); add(F::kHitBlocked, "blocked");
                if (!kind.empty()) h["kind"] = kind;
                hits.push_back(std::move(h));
                return RE::BSEventNotifyControl::kContinue;
            }

            RE::BSEventNotifyControl ProcessEvent(const RE::TESMagicEffectApplyEvent* e, RE::BSTEventSource<RE::TESMagicEffectApplyEvent>*) override {
                if (!on || !e || !e->target) return RE::BSEventNotifyControl::kContinue;
                std::lock_guard l(lock);
                auto* t = Of(e->target.get());
                if (!t) return RE::BSEventNotifyControl::kContinue;
                if (applied.size() >= 600) { ++cut; return RE::BSEventNotifyControl::kContinue; }
                auto* m = RE::TESForm::LookupByID(e->magicEffect);
                json x = {{"ms", Now()}, {"on", t->label}, {"effect", NameOf(m)}, {"id", Hex(e->magicEffect)}};
                if (e->caster) x["by"] = e->caster->IsPlayerRef() ? std::string("player") : Hex(e->caster->GetFormID());
                applied.push_back(std::move(x));
                return RE::BSEventNotifyControl::kContinue;
            }

            void Listen(bool yes) {
                auto* devices = RE::BSInputDeviceManager::GetSingleton();
                auto* events = RE::ScriptEventSourceHolder::GetSingleton();
                if (yes) {
                    on = true;
                    if (devices) devices->AddEventSink(static_cast<RE::BSTEventSink<RE::InputEvent*>*>(this));
                    if (events) { events->AddEventSink<RE::TESHitEvent>(this); events->AddEventSink<RE::TESMagicEffectApplyEvent>(this); }
                } else {
                    on = false;
                    if (devices) devices->RemoveEventSink(static_cast<RE::BSTEventSink<RE::InputEvent*>*>(this));
                    if (events) { events->RemoveEventSink<RE::TESHitEvent>(this); events->RemoveEventSink<RE::TESMagicEffectApplyEvent>(this); }
                }
            }

            json Report() {
                json people = json::object();
                for (auto& t : tracks) {
                    json r;
                    if (!t.name.empty()) r["name"] = t.name;
                    for (auto& v : t.values) {
                        if (v.low == v.from && v.high == v.from) continue;
                        json x = {{"from", Round(v.from)}, {"to", Round(v.last)}};
                        if (v.low < std::min(v.from, v.last)) x["low"] = Round(v.low);
                        if (v.high > std::max(v.from, v.last)) x["high"] = Round(v.high);
                        if (!v.drops.empty()) x["drops"] = v.drops;
                        if (v.lost >= 0.05) x["lost"] = Round(v.lost);
                        r["values"][v.name] = std::move(x);
                    }
                    for (auto& v : t.variables) {
                        if (!v.known) r["variables"][v.name] = "never readable (not on this actor, or no body loaded)";
                        else r["variables"][v.name] = v.steps.size() == 1 ? json(v.last) : v.steps;
                    }
                    json gained = json::array(), lost = json::array();
                    for (auto& [key, e] : t.effects) {
                        json x = {{"effect", e.name}, {"id", Hex(key.first)}};
                        if (!e.spell.empty() && e.spell != e.name) x["spell"] = e.spell;
                        if (!e.spellId.empty()) x["spellId"] = e.spellId;
                        if (!e.by.empty()) x["by"] = e.by;
                        if (!e.before) { x["at"] = e.since; if (e.until >= 0) x["until"] = e.until; gained.push_back(std::move(x)); }
                        else if (e.until >= 0) { x["at"] = e.until; lost.push_back(std::move(x)); }
                    }
                    if (!gained.empty()) r["effectsGained"] = std::move(gained);
                    if (!lost.empty()) r["effectsLost"] = std::move(lost);
                    if (t.states.size() > 1) r["states"] = t.states;
                    else if (t.state != "at ease") r["state"] = t.state;
                    if (auto a = t.who.get()) {
                        if (const float d = a->GetPosition().GetDistance(t.place); d > 15.0f) r["moved"] = std::round(d);
                        if (a->IsPlayerRef()) {
                            const auto now = ItemsOf(a.get());
                            json items = json::array();
                            auto note = [&](RE::FormID id, int n) { if (!n) return; if (items.size() >= 60) ++cut; else items.push_back({{"item", NameOf(RE::TESForm::LookupByID(id))}, {"id", Hex(id)}, {"count", n}}); };
                            for (auto& [id, n] : now) note(id, n - (t.items.contains(id) ? t.items.at(id) : 0));
                            for (auto& [id, n] : t.items) if (!now.contains(id)) note(id, -n);
                            if (!items.empty()) r["items"] = std::move(items);
                        }
                    }
                    if (!r.is_null() && !(r.size() == 1 && r.contains("name"))) people[t.label] = std::move(r);
                }
                json out = {{"changed", people}, {"frames", frames}};
                if (!frames) out["warning"] = "not one frame was seen: the game did not run, so nothing here says that nothing happened";
                if (!hits.empty()) out["hits"] = hits;
                // an effect that stays is under effectsGained already; the rest was over at once
                json instant = json::array();
                for (auto& x : applied) {
                    bool kept = false;
                    for (auto& t : tracks)
                        if (x["on"] == t.label)   // same person, same caster
                            for (auto& [key, e] : t.effects) kept |= !e.before && Hex(key.first) == x["id"].get<std::string>() && e.by == x.value("by", std::string());
                    if (kept) continue;
                    bool again = false;
                    for (auto& y : instant)
                        if (y["on"] == x["on"] && y["id"] == x["id"] && y.value("by", std::string()) == x.value("by", std::string())) { y["times"] = y.value("times", 1) + 1; again = true; break; }
                    if (!again) instant.push_back(x);
                }
                if (!instant.empty()) out["effectsApplied"] = instant;
                if (!stopped.empty()) out["keysStopped"] = stopped;
                if (cut) out["leftOut"] = std::format("{} more entries did not fit the lists", cut);
                return out;
            }
        };

        // Stands the target at a distance in front of the player. side: where the player stands as the target sees it, in degrees
        // clockwise from its nose (0 in front, 90 on its right, 180 behind).
        json Stage(RE::Actor* target, const json& s) {
            auto* player = RE::PlayerCharacter::GetSingleton();
            const float distance = std::clamp(s.value("distance", 120.0f), 30.0f, 4000.0f), side = s.value("side", 0.0f);
            const float yaw = player->GetAngleZ() * 57.29578f;
            const auto id = Hex(target->GetFormID());
            if (s.value("reset", true)) {
                Helpers::ExecuteConsoleCommand(id + ".dispelallspells");
                auto* v = target->AsActorValueOwner();
                v->RestoreActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kHealth, 1.0e6f);
                auto* p = player->AsActorValueOwner();
                for (auto av : { RE::ActorValue::kHealth, RE::ActorValue::kMagicka, RE::ActorValue::kStamina })
                    p->RestoreActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, av, 1.0e6f);
            }
            const float rad = player->GetAngleZ();
            Helpers::ExecuteConsoleCommand(std::format("{}.moveto player {:.1f} {:.1f} 0", id, std::sin(rad) * distance, std::cos(rad) * distance));
            Helpers::ExecuteConsoleCommand(std::format("{}.setangle z {:.1f}", id, std::fmod(yaw + 180.0f - side + 720.0f, 360.0f)));
            Helpers::ExecuteConsoleCommand(std::format("player.setangle x {:.1f}", s.value("pitch", 3.0f)));
            if (s.value("draw", true) && !player->AsActorState()->IsWeaponDrawn()) player->DrawWeaponMagicHands(true);
            return json::object();
        }
    }

    json Run(const json& params) {
        if (auto why = Helpers::NeedsAE(); !why.empty()) return {{"error", why}};
        std::vector<std::string> refs, commands;
        auto list = [](const json& v, std::vector<std::string>& out) {
            if (v.is_string()) { if (!v.get<std::string>().empty()) out.push_back(v.get<std::string>()); }
            else if (v.is_array()) for (auto& x : v) if (x.is_string()) out.push_back(x.get<std::string>());
        };
        list(params.value("refs", json(nullptr)), refs);
        list(params.value("command", json(nullptr)), commands);
        std::vector<std::string> values{ "Health", "Magicka", "Stamina" }, variables;
        list(params.value("values", json(nullptr)), values);
        list(params.value("variables", json(nullptr)), variables);
        const json stage = params.value("stage", json(nullptr));
        const std::string target = stage.is_object() ? stage.value("target", std::string()) : std::string();
        if (std::find(refs.begin(), refs.end(), "player") == refs.end()) refs.insert(refs.begin(), "player");
        if (!target.empty() && std::find(refs.begin(), refs.end(), target) == refs.end()) refs.push_back(target);
        if (refs.size() > 8) return {{"error", "At most 8 people can be watched at once"}};
        const double after = std::clamp(params.value("seconds", 1.5), 0.1, 30.0);
        const int repeat = std::clamp(params.value("repeat", 1), 1, 50);
        for (auto& c : commands) if (TestScene::MovesByLoading(c)) return {{"error", "This command opens a loading screen, which ends the watching: " + c}};

        // Everything a game-thread step touches belongs to it: this call may give up waiting while the step still runs.
        struct Request { json params, stage; std::vector<std::string> refs, commands, values, variables; std::string target; };
        const auto q = std::make_shared<const Request>(Request{ params, stage, refs, commands, values, variables, target });
        const double waitForHit = std::clamp(params.value("waitForHit", 0.0), 0.0, 10.0);

        const auto began = Clock::now();   // waiting for another watch to finish counts as well
        const json guard = Input::Guard();
        if (guard.contains("error")) return guard;
        std::lock_guard pressing(Input::Lock());
        if (Clock::now() - began > 60s) return {{"error", "Another watch or key press kept the keys for over a minute: ask again"}};
        // bystanders who join in would be counted as the player's doing; only a calm this call switched on is switched off again
        struct OwnCalm {
            bool on = false;
            json Off() {
                if (!on) return json::object();
                on = false;
                try { return OnGame([]() { return TestScene::SetCalm(false); }); }
                catch (...) { TaskQueue::Post([]() { TestScene::SetCalm(false); }); return {{"error", "calm is switched off as soon as the game answers"}}; }
            }
            ~OwnCalm() { Off(); }
        } calm;
        if (stage.is_object() && stage.value("calm", false) && !TestScene::IsCalm()) {
            calm.on = true;   // before the call: a step that is only waited for too short a time still switches it on
            const json c = OnGame([]() { return TestScene::SetCalm(true); });
            if (c.contains("error")) { calm.on = false; return c; }
        }
        json rounds = json::array();
        std::string trouble;
        for (int n = 0; n < repeat && trouble.empty(); ++n) {
            auto s = std::make_shared<Session>();
            auto cleanup = [s]() { s->Listen(false); s->Release(); };
            try {
                json r = OnGame([q, s]() -> json {
                    if (auto why = Input::NotNow(); !why.empty()) return {{"error", why}};
                    auto* player = RE::PlayerCharacter::GetSingleton();
                    if (!player || !player->Get3D()) return {{"error", "No game is loaded"}};
                    for (auto& ref : q->refs) {
                        RE::Actor* a = nullptr;
                        try { a = Helpers::ResolveActor(ref); } catch (...) {}
                        if (!a) return {{"error", "Not an actor in the world: " + ref}};
                        Track t;
                        t.label = a->IsPlayerRef() ? "player" : Hex(a->GetFormID());
                        t.who = a->GetHandle();
                        if (!a->IsPlayerRef()) t.name = NameOf(a);
                        for (auto& v : q->values) {
                            const auto av = RE::ActorValueList::GetSingleton()->LookupActorValueByName(v);
                            if (av == RE::ActorValue::kNone) return {{"error", "Unknown actor value: " + v}};
                            t.values.push_back({ v, av });
                        }
                        for (auto& v : q->variables) t.variables.push_back({ v });
                        s->tracks.push_back(std::move(t));
                    }
                    int end = 0;
                    for (auto& k : q->params.value("keys", json::array())) {
                        auto key = Input::Find(k.value("key", std::string()), k.value("control", std::string()));
                        if (!key) return {{"error", "Unknown key or control: " + k.dump()}};
                        Press p{ *key, std::clamp(k.value("at", 0), 0, 20000), std::clamp(k.value("hold", 60), 30, 20000) };
                        const auto named = k.value("control", std::string());
                        p.attack = named.empty() ? key->device == static_cast<int>(RE::INPUT_DEVICE::kMouse) && key->id < 2 : named.find("Attack") != std::string::npos;
                        end = std::max(end, p.at + p.hold);
                        s->presses.push_back(p);
                    }
                    s->deadline = end + 2000;
                    s->landsFrom = std::max(0, end - 150);
                    if (!q->target.empty()) {
                        auto* who = Helpers::ResolveActor(q->target);
                        if (!who || who->IsPlayerRef()) return {{"error", "stage needs a target other than the player"}};
                        if (who->IsDead()) return {{"error", "The target is dead"}};
                        if (who->IsDisabled() || !who->Get3D()) return {{"error", "The target is not loaded here"}};
                        Stage(who, q->stage);
                    }
                    return {{"end", end}};
                });
                if (r.contains("error")) { trouble = r["error"].get<std::string>(); break; }
                const int end = r["end"].get<int>();
                // with the weapon away the first attack or block press only draws it, and the test would show nothing
                const bool fights = std::any_of(s->presses.begin(), s->presses.end(), [](const Press& p) { return p.attack; });
                auto drawn = [](bool ask) {
                    return OnGame([ask]() -> json {
                        auto* player = RE::PlayerCharacter::GetSingleton();
                        if (ask && !player->AsActorState()->IsWeaponDrawn()) player->DrawWeaponMagicHands(true);
                        return {{"out", player->AsActorState()->GetWeaponState() == RE::WEAPON_STATE::kDrawn}};
                    })["out"].get<bool>();
                };
                if (fights) {
                    bool out = drawn(true);
                    for (int i = 0; !out && i < 40; ++i) { std::this_thread::sleep_for(100ms); out = drawn(i % 10 == 9); }
                    if (!out) { trouble = "The weapon could not be drawn within 4 s, so an attack would test nothing"; break; }
                }
                if (!target.empty()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(stage.value("settleMs", n ? 350 : 1500), 50, 5000)));
                    // the round before may still have it on the ground or reeling: that would be read as this round's doing
                    bool busy = true;
                    for (int i = 0; i < 60; ++i) {
                        const json still = OnGame([q]() -> json {
                            auto* who = Helpers::ResolveActor(q->target);
                            if (!who) return {{"error", "The target is gone"}};
                            if (who->IsDead()) return {{"error", "The target is dead"}};
                            bool reeling = false;
                            who->GetGraphVariableBool("IsStaggering", reeling);
                            return {{"busy", reeling || who->IsInRagdollState() || who->AsActorState()->GetKnockState() != RE::KNOCK_STATE_ENUM::kNormal}};
                        });
                        if (still.contains("error")) { trouble = still["error"].get<std::string>(); break; }
                        if (still["busy"] != true) {
                            busy = false;
                            if (i) {
                                OnGame([q]() -> json {
                                    json again = q->stage;
                                    again["reset"] = false;
                                    if (auto* who = Helpers::ResolveActor(q->target)) Stage(who, again);
                                    return json::object();
                                });
                                std::this_thread::sleep_for(300ms);
                            }
                            break;
                        }
                        std::this_thread::sleep_for(100ms);
                    }
                    if (trouble.empty() && busy) trouble = "The target was still staggering or down after 6 s";
                    if (!trouble.empty()) break;
                }

                r = OnGame([q, s]() -> json {
                    if (s->abandoned) return {{"error", "given up"}};
                    if (auto why = Input::NotNow(); !why.empty()) return {{"error", why}};
                    {
                        std::lock_guard l(s->lock);
                        s->start = Clock::now();
                        s->Sample(true);
                    }
                    if (s->abandoned) return {{"error", "given up"}};
                    s->Listen(true);
                    json said = json::array();
                    for (auto& c : q->commands) {
                        if (s->abandoned) break;
                        json x = Helpers::ExecuteConsoleCommand(c);
                        if (x.contains("error")) said.push_back(c + ": " + x["error"].dump());
                    }
                    return {{"said", said}};
                });
                if (r.contains("error")) { trouble = r["error"].get<std::string>(); break; }
                const auto after_ = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(after));
                const auto keysUp = s->start + std::chrono::milliseconds(end);
                auto until = keysUp + after_;
                const auto last = until + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(waitForHit));
                // an arrow or a spell can land late: then the watching goes on, and a moment past the hit
                for (bool seen = false; Clock::now() < until; std::this_thread::sleep_for(10ms))
                    if (waitForHit > 0.0 && !seen) {
                        if (s->hitByPlayer) { seen = true; until = std::max(keysUp + after_, Clock::now() + after_); }
                        else until = last;
                    }
                json round = OnGame([s]() -> json {
                    s->Listen(false);
                    s->Release();
                    std::lock_guard l(s->lock);
                    s->Sample(false);
                    return s->Report();
                });
                if (!r["said"].empty()) round["commandErrors"] = r["said"];
                rounds.push_back(std::move(round));
            } catch (const std::exception& e) {
                // whatever broke, and wherever the game is in it: the clean-up is queued behind that step and owns the session
                s->abandoned = true;
                TaskQueue::Post(cleanup);
                trouble = std::string("The game did not answer (") + e.what() + "); keys and watching are let go as soon as it does";
                break;
            }
            catch (...) {
                s->abandoned = true;
                TaskQueue::Post(cleanup);
                trouble = "Something in the game failed; keys and watching are let go";
                break;
            }
            if (Clock::now() - began > 90s && n + 1 < repeat) trouble = std::format("90 s were up after {} of {} rounds", n + 1, repeat);
        }
        const json off = calm.Off();
        if (rounds.empty()) return {{"error", trouble.empty() ? "Nothing was watched" : trouble}};
        json out = repeat == 1 ? rounds[0] : json{{"rounds", rounds}};
        if (!trouble.empty()) out["stoppedEarly"] = trouble;
        if (off.contains("error")) out["calmNote"] = off["error"];
        if (TestScene::IsCalm()) out["calm"] = "on: nobody notices or fights anybody (set_scene calm=off ends it)";
        return out;
    }
}
