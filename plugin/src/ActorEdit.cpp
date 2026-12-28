#include "ActorEdit.h"
#include "Helpers.h"
#include "TaskQueue.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <chrono>
#include <cmath>
#include <format>
#include <thread>

namespace Conduit::ActorEdit {
    namespace {
        std::string Hex(RE::FormID id) { return std::format("{:08X}", id); }

        RE::TESForm* Find(const std::string& id) {
            if (auto* f = RE::TESForm::LookupByEditorID(id)) return f;
            try { return RE::TESForm::LookupByID(Helpers::ParseFormId(id)); } catch (...) { return nullptr; }
        }

        const char* RankName(int rank) {
            static const char* n[] = { "archnemesis", "enemy", "foe", "rival", "acquaintance", "friend", "confidant", "ally", "lover" };
            return n[rank + 4];
        }

        json Rank(RE::Actor* actor) {
            auto* a = RE::PlayerCharacter::GetSingleton()->GetActorBase();
            auto* b = actor->GetActorBase();
            auto* rel = a && b ? RE::BGSRelationship::GetRelationship(a, b) : nullptr;
            return rel ? json(4 - static_cast<int>(rel->level.get())) : json(0);   // none kept = neutral; stored from lover (0) down to archnemesis (8)
        }
    }

    // What was asked and what is there now are two things: before / after always come back, done says whether they agree.
    static void Done(json& out, bool ok, const std::string& why) {
        out["done"] = ok;
        if (!ok) out["why"] = why; else out.erase("why");
    }

    json Change(const json& params) {
        const std::string refId = params.value("refId", std::string());
        RE::Actor* actor = nullptr;
        try { actor = Helpers::ResolveActor(refId); } catch (...) {}
        if (!actor) return {{"error", "no actor with this refId: " + refId}};
        const bool player = actor->IsPlayerRef();
        const std::string what = params.value("what", std::string()), form = params.value("form", std::string());
        const bool remove = params.value("remove", false);
        const auto value = params.contains("value") && params["value"].is_number() ? std::optional(params["value"].get<double>()) : std::nullopt;
        if (value && !(std::fabs(*value) <= 3.4e38)) return {{"error", "value does not fit"}};
        const auto whole = [&](int lo, int hi) { return value && *value >= lo && *value <= hi && *value == std::floor(*value); };
        json out = {{"actor", Helpers::GetRefName(actor)}, {"refId", Hex(actor->GetFormID())}, {"what", what}};
        const auto done = [&](const RE::TESForm* f, bool before, bool after) {
            out["form"] = {{"formId", Hex(f->GetFormID())}, {"name", Helpers::GetFormName(f->GetFormID())}};
            out["before"] = before;
            out["after"] = after;
            Done(out, after != remove, std::format("the game did not {} it", remove ? "remove" : "add"));
            return out;
        };

        if (what == "spell") {
            auto* f = Find(form);
            auto* spell = f ? f->As<RE::SpellItem>() : nullptr;
            if (!spell) return {{"error", "no spell or ability with this id: " + form}};
            const bool before = actor->HasSpell(spell);
            if (remove) { if (before) actor->RemoveSpell(spell); }
            else if (!before) actor->AddSpell(spell);
            json r = done(spell, before, actor->HasSpell(spell));
            if (remove && r["after"] == true) r["why"] = "still there: spells of the race or the base record cannot be taken away";
            return r;
        }
        if (what == "perk") {
            auto* f = Find(form);
            auto* perk = f ? f->As<RE::BGSPerk>() : nullptr;
            if (!perk) return {{"error", "no perk with this id: " + form}};
            if (!player) return {{"error", "perks can be changed on the player only: other people keep theirs in the shared base record"}};
            const bool before = actor->HasPerk(perk);
            if (remove) { if (before) actor->RemovePerk(perk); }
            else if (!before) actor->AddPerk(perk);
            out["perk"] = Hex(perk->GetFormID());   // read back a moment later (ChangeAndCheck): the game removes perks late
            out["form"] = {{"formId", Hex(perk->GetFormID())}, {"name", Helpers::GetFormName(perk->GetFormID())}};
            out["before"] = before;
            return out;
        }
        if (what == "faction") {
            auto* f = Find(form);
            auto* faction = f ? f->As<RE::TESFaction>() : nullptr;
            if (!faction) return {{"error", "no faction with this id: " + form}};
            const auto rankNow = [&] { return actor->IsInFaction(faction) ? json(actor->GetFactionRank(faction, player)) : json(nullptr); };
            const bool before = actor->IsInFaction(faction);
            const json rankBefore = rankNow();
            if (!remove && value && !whole(0, 127)) return {{"error", "value is the rank, a whole number from 0 to 127 (remove=true takes the actor out)"}};
            const int rank = static_cast<int>(remove ? 0 : value.value_or(0));
            if (remove) { if (before) actor->RemoveFromFaction(faction); }
            else actor->AddToFaction(faction, static_cast<std::int8_t>(rank));
            json r = done(faction, before, actor->IsInFaction(faction));
            r["rankBefore"] = rankBefore;
            r["rankAfter"] = rankNow();   // read back, not what was asked for
            if (!remove && r["done"] == true && r["rankAfter"] != rank) Done(r, false, std::format("in the faction, but the rank is not {}", rank));
            return r;
        }
        if (what == "relationship") {
            if (player) return {{"error", "relationship is between the player and somebody else: give a refId"}};
            if (!whole(-4, 4)) return {{"error", "value must be a whole number from -4 (archnemesis) to 4 (lover)"}};
            const int rank = static_cast<int>(*value);
            out["before"] = Rank(actor);
            Helpers::ExecuteConsoleCommand(std::format("{:08X}.setrelationshiprank player {}", actor->GetFormID(), rank));   // it creates the relationship when there is none
            out["after"] = Rank(actor);
            out["means"] = RankName(out["after"].get<int>());
            Done(out, out["after"] == rank, "the game did not take the rank");
            if (const auto* base = actor->GetActorBase()) out["base"] = Hex(base->GetFormID());   // kept there: everybody made from it shares the rank
            return out;
        }
        if (what == "value") {
            const auto av = Helpers::ResolveActorValue(form);
            if (!av) return {{"error", "no actor value with this name: " + form}};
            if (!value) return {{"error", "value is missing"}};
            auto* owner = actor->AsActorValueOwner();
            out["form"] = form;
            out["before"] = owner->GetActorValue(*av);
            owner->SetActorValue(*av, static_cast<float>(*value));
            out["after"] = owner->GetActorValue(*av);
            out["note"] = "sets the base value; effects still add to it";
            return out;
        }
        return {{"error", "what must be spell, perk, faction, relationship or value"}};
    }

    json ChangeAndCheck(const json& params) {
        json r = TaskQueue::RunOnGameThread([params]() { return Change(params); });
        if (!r.contains("perk")) return r;
        const auto id = static_cast<RE::FormID>(std::stoul(r["perk"].get<std::string>(), nullptr, 16));
        r.erase("perk");
        const bool remove = params.value("remove", false);
        for (int i = 0; i < 20; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const json has = TaskQueue::RunOnGameThread([id]() {
                auto* perk = RE::TESForm::LookupByID<RE::BGSPerk>(id);
                return json{{"has", perk && RE::PlayerCharacter::GetSingleton()->HasPerk(perk)}};
            });
            if (has.contains("error")) return has;
            r["after"] = has["has"];
            if (r["after"] != remove) break;
        }
        Done(r, r["after"] != remove, std::format("the game did not {} it", remove ? "remove" : "add"));
        return r;
    }

    json ControlQuest(const json& params) {
        const std::string id = params.value("quest", std::string()), action = params.value("action", std::string("read"));
        auto* f = Find(id);
        auto* quest = f ? f->As<RE::TESQuest>() : nullptr;
        if (!quest) return {{"error", "no quest with this id: " + id}};
        const auto state = [&] {
            return json{{"running", Helpers::QuestRunning(quest)}, {"completed", quest->IsCompleted()}, {"stage", quest->GetCurrentStageID()}};
        };
        json out = {{"quest", {{"formId", Hex(quest->GetFormID())}, {"editorId", Helpers::EditorId(quest)}, {"name", Helpers::GetFormName(quest->GetFormID())}}}, {"before", state()}};
        const std::string hex = Hex(quest->GetFormID());
        if (action == "start") out["accepted"] = quest->Start();
        else if (action == "stop") quest->Stop();
        else if (action == "complete") Helpers::ExecuteConsoleCommand("completequest " + hex);
        else if (action == "reset") Helpers::ExecuteConsoleCommand("resetquest " + hex);
        else if (action != "read") return {{"error", "action must be read, start, stop, complete or reset"}};
        out["after"] = state();
        if (action == "start" || action == "stop")
            out["note"] = "a quest starts and stops over the next frames: ask again with action=read. One the story manager starts can refuse a plain start";
        return out;
    }
}
