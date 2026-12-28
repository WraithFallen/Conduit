#include "StoryEvent.h"
#include "Helpers.h"
#include "PapyrusBridge.h"
#include "QuestManager.h"
#include "TaskQueue.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

// The story manager is a tree: an event at the root, branches, and nodes that list quests. A quest starts when the conditions on
// the whole path hold, and a random node picks one of several. Forcing touches only what is BELOW the branch that names the
// keyword, so no other event is answered meanwhile: the path's conditions are taken off, everything beside it gets one that never
// holds, and all of it is put back before the command returns. Nothing of this is saved.

namespace Conduit::StoryEvent {
    using json = nlohmann::json;
    namespace {
        using Node = RE::BGSStoryManagerNodeBase;
        using Op = RE::CONDITION_ITEM_DATA::OpCode;

        std::string Hex(const RE::TESForm* f) { return std::format("{:08X}", f->GetFormID()); }

        json Ref(const RE::TESForm* f) {
            json r = {{"id", Hex(f)}};
            if (auto e = Helpers::EditorId(f); !e.empty()) r["editorId"] = e;
            if (auto n = Helpers::GetFormName(f->GetFormID()); !n.empty()) r["name"] = n;
            return r;
        }

        RE::TESForm* Find(const std::string& text) {
            RE::TESForm* f = nullptr;
            try { f = RE::TESForm::LookupByID(Helpers::ParseFormId(text)); } catch (...) {}
            return f ? f : RE::TESForm::LookupByEditorID(text);
        }

        // GetEventData(function, member, form): two 16-bit numbers in the first parameter (0 is it, 1 in list, 2 the value, 3 has
        // keyword; the member as two letters: K1, L1, L2, R1, R2, V1, V2), the form in the second (xEdit's layout)
        struct Asked {
            std::uint16_t function;
            std::string member;
            RE::TESForm* form;
            Op op;
            float value;
        };

        std::vector<Asked> EventLines(const RE::TESCondition& list) {
            std::vector<Asked> out;
            int n = 0;
            for (auto* i = list.head; i && n < 500; i = i->next, ++n) {
                const auto& d = i->data;
                if (d.functionData.function != RE::FUNCTION_DATA::FunctionID::kGetEventData) continue;
                const auto raw = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(d.functionData.params[0]));
                const auto p = reinterpret_cast<std::uintptr_t>(d.functionData.params[1]);
                RE::TESForm* f = p > 0xFFFFFFFF ? static_cast<RE::TESForm*>(d.functionData.params[1]) : p ? RE::TESForm::LookupByID(static_cast<RE::FormID>(p)) : nullptr;
                if (f && (!Helpers::FormReadable(f) || RE::TESForm::LookupByID(f->GetFormID()) != f)) f = nullptr;
                const char m[3] = { static_cast<char>(raw >> 16 & 0xFF), static_cast<char>(raw >> 24 & 0xFF), 0 };
                out.push_back({ static_cast<std::uint16_t>(raw & 0xFFFF), m, f, d.flags.opCode,
                                d.flags.global && d.comparisonValue.g ? d.comparisonValue.g->value : d.comparisonValue.f });
            }
            return out;
        }

        bool Wants(const Asked& a) { return a.op == Op::kEqualTo ? a.value != 0.0f : a.op == Op::kNotEqualTo && a.value == 0.0f; }

        std::string Text(const Asked& a) {
            constexpr const char* kOps[] = { "==", "!=", ">", ">=", "<", "<=" };
            constexpr const char* kWhat[] = { "is", "is in", "value", "has keyword" };
            const auto op = static_cast<std::size_t>(a.op);
            return std::format("{} {}{} {} {}", a.member, a.function < 4 ? kWhat[a.function] : "?", a.form ? " " + (Helpers::EditorId(a.form).empty() ? Hex(a.form) : Helpers::EditorId(a.form)) : "",
                               op < 6 ? kOps[op] : "?", a.value);
        }

        // what one node needs from the event, and the way down to it
        struct Route {
            std::vector<Node*> path;        // the quest's node first, the event last
            std::size_t gate = 0;           // index of the node that names the keyword; everything below it can be forced
            RE::BGSKeyword* keyword = nullptr;
            bool ownKeyword = false;        // the quest itself asks for the keyword: its conditions stay
            std::optional<int> v1, v2;
            RE::TESForm* location = nullptr;
            std::vector<std::string> lines;
        };

        std::vector<Route> Routes(RE::TESQuest* quest) {
            std::vector<Route> out;
            for (auto* n : RE::TESDataHandler::GetSingleton()->GetFormArray(RE::FormType::StoryManagerQuestNode)) {
                auto* node = n ? static_cast<RE::BGSStoryManagerQuestNode*>(n) : nullptr;
                if (!node || node->IsDeleted() || std::find(node->quests.begin(), node->quests.end(), quest) == node->quests.end()) continue;
                Route r;
                for (const auto* list : { &quest->storyManagerConditions, &quest->objConditions })   // the marriage names its keyword here, not in the tree
                    for (const auto& a : EventLines(*list)) {
                        r.lines.push_back("quest: " + Text(a));
                        if (a.member == "K1" && a.function == 0 && a.form && Wants(a) && !r.keyword) { r.keyword = a.form->As<RE::BGSKeyword>(); r.ownKeyword = true; }
                    }
                for (Node* at = node; at && r.path.size() < 64; at = at->parent) {
                    r.path.push_back(at);
                    for (const auto& a : EventLines(at->conditions)) {
                        r.lines.push_back(Text(a));
                        if (a.member == "K1" && a.function == 0 && a.form && Wants(a)) {
                            if (!r.keyword) r.keyword = a.form->As<RE::BGSKeyword>();   // the one closest to the quest
                            r.gate = r.path.size() - 1;                                 // the one closest to the event
                        }
                        if (a.member == "L1" && a.function == 0 && a.form && Wants(a) && !r.location) r.location = a.form;
                        if (a.function == 2 && (a.member == "V1" || a.member == "V2")) {
                            const int v = static_cast<int>(a.value) + (a.op == Op::kGreaterThan || a.op == Op::kNotEqualTo ? 1 : a.op == Op::kLessThan ? -1 : 0);
                            auto& slot = a.member == "V1" ? r.v1 : r.v2;
                            if (!slot || a.op == Op::kEqualTo) slot = v;
                        }
                    }
                }
                out.push_back(std::move(r));
            }
            return out;
        }

        // the nearest wilderness trigger in the loaded area, with the hold and the owner markers its script carries
        struct Trigger { RE::TESObjectREFR* ref = nullptr; RE::TESForm* hold = nullptr; RE::TESForm* imperial = nullptr; RE::TESForm* sons = nullptr; float distance = 0; };

        Trigger NearestTrigger(bool road, RE::TESObjectREFR* only) {
            Trigger best;
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
            auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
            if (!player || !policy) return best;
            auto look = [&](RE::TESObjectREFR* ref) {
                if (!ref || ref->IsDeleted() || (!only && ref->IsDisabled())) return;
                const auto* base = ref->GetBaseObject();
                if (!base || base->GetFormType() != RE::FormType::Activator) return;
                const float d = ref->GetPosition().GetDistance(player->GetPosition());
                if (best.ref && d >= best.distance) return;
                RE::BSTSmartPointer<RE::BSScript::Object> obj;
                const auto h = policy->GetHandleForObject(ref->GetFormType(), ref);
                if (h == policy->EmptyHandle() || !vm->FindBoundObject(h, "WETriggerScript", obj) || !obj) return;
                auto form = [&](const char* name) -> RE::TESForm* {
                    auto* v = obj->GetProperty(name);
                    return v && v->IsObject() && !v->IsNoneObject() ? v->Unpack<RE::TESForm*>() : nullptr;
                };
                const auto* onRoad = obj->GetProperty("RoadEncounter");
                if (!only && onRoad && onRoad->IsBool() && onRoad->GetBool() != road) return;
                best = { ref, form("myHoldLocation"), form("WEHoldImperialRef"), form("WEHoldSonsRef"), d };
            };
            if (only) look(only);
            else Helpers::EachLoadedRef(look);
            return best;
        }

        // ---- forcing

        struct Undo {
            std::vector<std::pair<RE::TESCondition*, RE::TESConditionItem*>> heads;
            std::vector<std::pair<Node*, std::uint32_t>> limits;
            std::vector<std::pair<Node*, Node::Flags>> flags;
            std::vector<std::pair<float*, float>> hours;
        };

        RE::TESConditionItem* Never() {   // GetRandomPercent < -1
            static RE::TESConditionItem* item = [] {
                auto* i = static_cast<RE::TESConditionItem*>(RE::calloc(1, sizeof(RE::TESConditionItem)));
                i->data.functionData.function = RE::FUNCTION_DATA::FunctionID::kGetRandomPercent;
                i->data.comparisonValue.f = -1.0f;
                i->data.flags.opCode = Op::kLessThan;
                return i;
            }();
            return item;
        }

        void Swap(Undo& u, RE::TESCondition& list, RE::TESConditionItem* to) {
            if (list.head == to) return;
            u.heads.emplace_back(&list, list.head);
            list.head = to;
        }

        void Force(const Route& r, RE::TESQuest* quest, Undo& u) {   // into the caller's list, so a fault half-way can still be undone
            for (std::size_t i = r.gate; i > 0; --i) {
                auto* parent = static_cast<RE::BGSStoryManagerBranchNode*>(r.path[i]);
                for (auto* child : parent->children)
                    if (child) Swap(u, child->conditions, child == r.path[i - 1] ? nullptr : Never());
            }
            for (std::size_t i = 0; i <= r.gate && i < r.path.size(); ++i)
                if (r.path[i]->maxQuests) { u.limits.emplace_back(r.path[i], r.path[i]->maxQuests); r.path[i]->maxQuests = 0; }
            auto* node = static_cast<RE::BGSStoryManagerQuestNode*>(r.path[0]);
            using Repeat = Node::Flags::QuestFlag;   // "every quest once before one comes again", and the hours a quest rests after it ran
            if (node->flags.questFags.any(Repeat::kDoAllBeforeRepeating)) { u.flags.emplace_back(node, node->flags); node->flags.questFags.reset(Repeat::kDoAllBeforeRepeating); }
            if (auto it = node->perQuestHoursUntilReset.find(quest); it != node->perQuestHoursUntilReset.end() && it->second != 0.0f) { u.hours.emplace_back(&it->second, it->second); it->second = 0.0f; }
            for (auto* q : node->quests)   // a running quest cannot start again: leave its lists alone
                if (q && (q == quest ? !r.ownKeyword : !Helpers::QuestRunning(q))) Swap(u, q->storyManagerConditions, q == quest ? nullptr : Never());
        }

        void PutBack(Undo& u) {
            for (auto it = u.heads.rbegin(); it != u.heads.rend(); ++it) it->first->head = it->second;
            for (auto it = u.limits.rbegin(); it != u.limits.rend(); ++it) it->first->maxQuests = it->second;
            for (auto& [n, f] : u.flags) n->flags = f;
            for (auto& [at, v] : u.hours) *at = v;
            u = {};
        }

        std::set<RE::TESQuest*> Running() {
            std::set<RE::TESQuest*> out;
            for (auto* q : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::TESQuest>())
                if (q && Helpers::QuestRunning(q)) out.insert(q);
            return out;
        }
    }

    json Start(const json& params) {
        const auto text = [params](const char* k) { const auto it = params.find(k); return it != params.end() && it->is_string() ? it->get<std::string>() : std::string(); };
        const auto number = [params](const char* k) -> std::optional<int> { const auto it = params.find(k); return it != params.end() && it->is_number_integer() ? std::optional(it->get<int>()) : std::nullopt; };
        const bool force = params.value("force", true), readOnly = params.value("read", false);

        static std::mutex one;   // two at once would put each other's changes back
        std::unique_lock lock(one, std::try_to_lock);
        if (!lock) return {{"error", "another start_story_quest is still running"}};
        struct Plan { RE::TESQuest* quest = nullptr; Route route; std::set<RE::TESQuest*> before; Undo undo; };
        auto plan = std::make_shared<Plan>();
        json out = TaskQueue::RunOnGameThread([text, number, force, readOnly, plan]() -> json {   // copies only: a late run must not touch this stack
            auto* f = Find(text("quest"));
            plan->quest = f ? f->As<RE::TESQuest>() : nullptr;
            if (!plan->quest) return {{"error", "no quest with this id: " + text("quest")}};
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player || !player->GetParentCell()) return {{"error", "No game is loaded"}};
            json r = {{"quest", Ref(plan->quest)}};
            auto routes = Routes(plan->quest);
            if (routes.empty()) return {{"error", Hex(plan->quest) + " is in no story manager node: start it with control_quest or its own script"}};
            json nodes = json::array();
            const Route* pick = nullptr;
            for (const auto& w : routes) {
                json n = {{"node", Hex(w.path[0])}, {"asksTheEvent", w.lines}};
                if (w.keyword) n["keyword"] = Ref(w.keyword);
                const auto* q = static_cast<RE::BGSStoryManagerQuestNode*>(w.path[0]);
                if (const auto it = q->perQuestHoursUntilReset.find(plan->quest); it != q->perQuestHoursUntilReset.end()) n["restsHours"] = it->second;
                n["lastRun"] = q->childrenLastRun;
                n["maxQuests"] = q->maxQuests;
                nodes.push_back(std::move(n));
                if (w.keyword && !pick) pick = &w;
            }
            if (readOnly) { r["nodes"] = std::move(nodes); return r; }
            if (!pick) return {{"error", "the game starts this quest from an event of its own (a kill, a level, a change of place ...), not from a script's keyword: cause that event. asksTheEvent of read=true says what it looks at"}};
            if (Helpers::QuestRunning(plan->quest)) return {{"error", "the quest is already running: control_quest action=stop first"}};
            if (plan->quest->data.flags.any(RE::QuestFlag::kStageWait))   // its last stage deletes the people it made, which waits until they are out of sight
                return {{"error", "STILL_STOPPING: the quest is clearing up after its last run and cannot start before that ends: go somewhere else for a moment (its people are deleted once nobody sees them)"}};
            plan->route = *pick;

            const auto keywordName = Helpers::EditorId(pick->keyword);
            const bool wilderness = keywordName == "WEStart" || keywordName == "WERoadStart";
            RE::TESForm* args[3] = {};   // location, ref1, ref2
            const char* names[3] = { "location", "ref1", "ref2" };
            for (int i = 0; i < 3; ++i) {
                const auto want = text(names[i]);
                if (want.empty()) continue;
                args[i] = want == "player" ? player : Find(want);
                if (!args[i]) return {{"error", std::string("nothing has this ") + names[i] + " id: " + want}};
            }
            if (wilderness) {
                const auto t = NearestTrigger(keywordName == "WERoadStart", args[1] ? args[1]->As<RE::TESObjectREFR>() : nullptr);
                if (!t.ref) return {{"error", "NO_TRIGGER: no wilderness encounter trigger is loaded around the player"}};
                r["trigger"] = {{"refId", Hex(t.ref)}, {"distance", std::round(t.distance)}};
                args[1] = t.ref;
                if (!args[0]) args[0] = t.hold;
                if (!args[2]) args[2] = text("side") == "stormcloak" ? t.sons : t.imperial;
            }
            if (!args[0]) args[0] = pick->location;
            json list = json::array(), sent = {{"keyword", Ref(pick->keyword)}};
            for (int i = 0; i < 3; ++i) {
                list.push_back(args[i] ? json{{"form", Hex(args[i])}} : json(nullptr));
                if (args[i]) sent[names[i]] = Ref(args[i]);
            }
            const int v1 = number("value1").value_or(pick->v1.value_or(0)), v2 = number("value2").value_or(pick->v2.value_or(0));
            list.push_back(v1);
            list.push_back(v2);
            sent["value1"] = v1;
            sent["value2"] = v2;
            r["sent"] = std::move(sent);
            r["call"] = {{"self", Hex(pick->keyword)}, {"args", std::move(list)}};
            plan->before = Running();
            if (force) Force(plan->route, plan->quest, plan->undo);
            return r;
        });
        if (out.contains("error")) TaskQueue::Post([plan]() { PutBack(plan->undo); });   // a call that timed out may still run: this comes after it
        if (out.contains("error") || readOnly) return out;

        json answer;
        bool running = false;
        const auto call = out["call"];
        out.erase("call");
        try {
            answer = PapyrusBridge::CallPapyrusFunction("Keyword", "SendStoryEventAndWait", call);
            for (int i = 0; i < 40 && !running; ++i) {   // the answer can come before the quest counts as running
                const json now = TaskQueue::RunOnGameThread([plan]() { return json{{"on", Helpers::QuestRunning(plan->quest)}}; });
                running = now.value("on", false);
                if (running || (!answer.contains("error") && i >= 8)) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        } catch (const std::exception& e) {
            answer = {{"error", e.what()}};
        }
        json end;
        bool back = false;
        for (int i = 0; i < 5; ++i) {   // whatever happened, the tree goes back as it was
            try {
                end = TaskQueue::RunOnGameThread([plan]() { PutBack(plan->undo); return json::object(); });
                if (end.contains("error")) continue;
                back = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(700));   // a fresh quest counts as not running again while its first stage starts
                end = TaskQueue::RunOnGameThread([plan]() {
                    json started = json::array();
                    for (auto* q : Running()) if (!plan->before.contains(q)) started.push_back(Ref(q));
                    return json{{"started", std::move(started)}};
                });
                if (!end.contains("error")) break;
            } catch (const std::exception& e) {
                end = {{"error", e.what()}};
            }
        }
        if (!back) {   // a job that timed out is dropped: leave one behind that is not
            TaskQueue::Post([plan]() { PutBack(plan->undo); });
            return {{"error", "the game was too busy to put the story manager back at once (" + end.value("error", std::string("?")) + "); it follows when the game answers again. Do not save, better quit this game"}};
        }

        out["running"] = running;
        out["started"] = end.value("started", json::array());
        if (answer.contains("error")) out["answer"] = answer["error"];
        if (!running)
            out["note"] = force ? "refused although nothing else could answer: a required alias found nobody (get_quest_aliases), or the game was paused"
                                : "the story manager chose otherwise: force=true lets only this quest answer";
        return out;
    }
}
