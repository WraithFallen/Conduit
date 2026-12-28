#include "TestScene.h"
#include "EventSystem.h"
#include "Helpers.h"
#include "TaskQueue.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <memory>
#include <mutex>
#include <vector>
#include <optional>
#include <thread>

// CALM is two engine switches the console flips: ProcessLists::runDetection (tdetect: nobody notices anybody, so no new fight
// starts) and the combat AI flag (tcai). The console's own commands are used, because tdetect also makes everyone
// forget what they had noticed; each is flipped only when it is not already as wanted. Fights under way are stopped.
// READY means: no loading screen, the player has a body, every cell around is attached, and the number of drawn objects has
// stopped growing.

namespace Conduit::TestScene {
    namespace {
        using namespace std::chrono_literals;
        using Clock = std::chrono::steady_clock;
        std::atomic<bool> g_calm{ false };

        json OnGame(std::function<json()> f) { return TaskQueue::RunOnGameThread(std::move(f)); }

        // nobody outside can read the game's flag here, so this follows our own tcai (the game starts with it on)
        bool g_combatAI = true;
        bool* CombatAI() { return &g_combatAI; }

        void ToggleCombatAI() {
            Helpers::ExecuteConsoleCommand("tcai");
            g_combatAI = !g_combatAI;
        }

        int StopFights() {
            int n = 0;
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* lists = RE::ProcessLists::GetSingleton();
            if (!player || !lists) return 0;
            std::vector<RE::ActorHandle> all;   // stopping a fight may change the list
            for (auto& h : lists->highActorHandles) all.push_back(h);
            for (auto& h : all)   // a scene's own fight belongs to its quest
                if (auto a = h.get(); a && a.get() != player && !a->IsDead() && a->IsInCombat() && !a->GetCurrentScene()) { a->StopCombat(); ++n; }
            if (player->IsInCombat()) player->StopCombat();
            return n;
        }

        json Calm(bool on) {
            auto* lists = RE::ProcessLists::GetSingleton();
            if (!lists) return {{"error", "The game's actor lists are not ready"}};
            if (auto why = Helpers::NeedsAE(); !why.empty()) return {{"error", why}};
            const bool detected = lists->runDetection, fought = *CombatAI();
            if (lists->runDetection == on) Helpers::ExecuteConsoleCommand("tdetect");
            if (*CombatAI() == on) ToggleCombatAI();
            json r = {{"calm", !lists->runDetection && !*CombatAI()}, {"detection", lists->runDetection}, {"combatAI", *CombatAI()}};
            // both switches must be as asked. Half a calm is taken back; half a return stays ours, so the next chance tries again.
            const bool done = lists->runDetection != on && *CombatAI() != on;
            if (!done && on) {
                if (lists->runDetection != detected) Helpers::ExecuteConsoleCommand("tdetect");
                if (*CombatAI() != fought) ToggleCombatAI();
            }
            if (!done) return {{"error", "The calm switches did not take: detection " + std::string(lists->runDetection ? "on" : "off") + ", combat AI " + (*CombatAI() ? "on" : "off")}};
            if (on) r["fightsStopped"] = StopFights();
            g_calm = on;
            return r;
        }

        // drawn objects in the attached cells, and the cells still coming; -1 while there is nothing to stand on
        struct Around { int drawn = -1, coming = 0; };
        Around Look() {
            auto* tes = RE::TES::GetSingleton();
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!tes || !player || !player->GetParentCell() || !player->Get3D(false)) return {};
            int n = 0, coming = 0;
            auto count = [&](RE::TESObjectCELL* cell) {
                if (!cell || !Helpers::FormReadable(cell)) return;
                if (!cell->IsAttached()) { ++coming; return; }
                    cell->ForEachReference([&](RE::TESObjectREFR* ref) {
                        if (ref && Helpers::FormReadable(ref) && ref->Get3D()) ++n;
                        return RE::BSContainer::ForEachResult::kContinue;
                    });
            };
            if (auto* in = tes->interiorCell) count(in);
            else if (auto* grid = tes->gridCells)
                for (std::uint32_t x = 0; x < grid->length; ++x)
                    for (std::uint32_t y = 0; y < grid->length; ++y) count(grid->GetCell(x, y));
            return { n, coming };
        }

        json WaitReady(double seconds) {
            const auto start = Clock::now();
            const auto end = start + std::chrono::duration<double>(seconds);
            int last = -2, still = 0, coming = -1;
            while (Clock::now() < end) {
                std::this_thread::sleep_for(200ms);
                if (EventSystem::LoadingScreenActive()) { still = 0; last = -2; continue; }
                int now = -1;
                try {
                    const json r = OnGame([]() -> json { const auto a = Look(); return {{"n", a.drawn}, {"c", a.coming}}; });
                    now = r["n"].get<int>();
                    if (const int c = r["c"].get<int>(); c != coming) { coming = c; still = 0; last = -2; }   // a cell just came: its objects are still to come
                } catch (...) { still = 0; last = -2; continue; }
                // counted from where the quiet began, so a slow trickle is not quiet; a bird more or less is
                if (now > 0 && std::abs(now - last) <= 2) ++still; else { still = 0; last = now; }
                // a cell can stay unattached for good at the edge of a world: then a longer quiet has to do
                if (still >= (coming ? 20 : 5) && !EventSystem::LoadingScreenActive())
                {
                    json r = {{"ready", true}, {"objects", now}, {"waited", std::round(std::chrono::duration<double>(Clock::now() - start).count() * 10.0) / 10.0}};
                    if (coming) r["note"] = std::format("{} cells around never came in; nothing else changed for {} s", coming, still / 5);
                    return r;
                }
            }
            return {{"ready", false}, {"objects", last}};
        }

        RE::TESObjectREFR* FindRef(const std::string& id) {
            try {
                auto* f = RE::TESForm::LookupByID(Helpers::ParseFormId(id));
                return f ? f->As<RE::TESObjectREFR>() : nullptr;
            } catch (...) { return nullptr; }
        }

        std::optional<float> Num(const json& p, const char* key) {
            const auto it = p.find(key);
            return it != p.end() && it->is_number() ? std::optional(it->get<float>()) : std::nullopt;
        }

        RE::TESQuest* FindQuest(const std::string& id) {
            RE::TESForm* f = nullptr;
            try { f = RE::TESForm::LookupByID(Helpers::ParseFormId(id)); } catch (...) {}
            if (!f) f = RE::TESForm::LookupByEditorID(id);
            return f ? f->As<RE::TESQuest>() : nullptr;
        }

        json QuestNow(const RE::TESQuest* q) { return {{"stage", q->currentStage}, {"running", Helpers::QuestRunning(q)}, {"completed", q->IsCompleted()}}; }
    }

    bool IsCalm() {   // what the game does, not what was asked: tdetect in the console may have changed it since
        auto* lists = RE::ProcessLists::GetSingleton();
        return g_calm && lists && !lists->runDetection;
    }
    json SetCalm(bool on) { return Calm(on); }

    void OnLeaveGame() {
        if (!g_calm) return;
        if (Calm(false).contains("error")) SKSE::log::warn("calm could not be switched off completely; it is tried again at the next load");
    }

    bool MovesByLoading(const std::string& command) {
        const auto from = command.find_first_not_of(" \t");
        if (from == std::string::npos) return false;
        auto word = command.substr(from, command.find_first_of(" \t", from) - from);
        std::transform(word.begin(), word.end(), word.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return word == "coc" || word == "cow" || word == "centeroncell" || word == "centeronworld";
    }

    json RunMove(const std::string& command) {
        auto place = []() -> json {
            auto* p = RE::PlayerCharacter::GetSingleton();
            if (!p || !p->GetParentCell()) return {{"cell", nullptr}};
            return {{"cell", std::format("{:08X}", p->GetParentCell()->GetFormID())}, {"x", p->GetPositionX()}, {"y", p->GetPositionY()}};
        };
        const json before = OnGame(place);
        // the clock runs from the moment the game takes the command, not from the asking; one it has not taken in time is called off
        struct Move { std::mutex lock; int phase = 0; json said; };   // 0 waiting, 1 running, 2 done, 3 called off
        auto move = std::make_shared<Move>();
        auto phase = [move]() { std::lock_guard l(move->lock); return move->phase; };
        const auto asked = Clock::now();
        TaskQueue::Post([command, move]() {
            { std::lock_guard l(move->lock); if (move->phase == 3) return; move->phase = 1; }
            json said = Helpers::ExecuteConsoleCommand(command);
            std::lock_guard l(move->lock);
            move->said = std::move(said);
            move->phase = 2;
        });
        while (phase() == 0) {
            if (Clock::now() - asked > 10s) {
                std::lock_guard l(move->lock);
                if (move->phase == 0) { move->phase = 3; return {{"error", "The game did not take the command within 10 s (busy or paused?): " + command + ". It was called off"}}; }
            }
            std::this_thread::sleep_for(5ms);
        }
        const auto start = Clock::now();
        bool screen = false;
        while (Clock::now() - start < 4s && !(screen = EventSystem::LoadingScreenActive())) std::this_thread::sleep_for(10ms);
        while (screen && Clock::now() - start < 75s && EventSystem::LoadingScreenActive()) std::this_thread::sleep_for(20ms);
        if (EventSystem::LoadingScreenActive()) return {{"error", "Still loading after 75 s: " + command}};
        json after;
        while (after.is_null() && Clock::now() - asked < 85s) {
            try { after = OnGame(place); } catch (...) { std::this_thread::sleep_for(250ms); }
        }
        if (after.is_null()) return {{"error", "The game does not answer after: " + command}};
        const bool moved = after["cell"] != before["cell"] || (after.contains("x") && before.contains("x") &&
                           std::hypot(after["x"].get<double>() - before["x"].get<double>(), after["y"].get<double>() - before["y"].get<double>()) > 100.0);
        json out = {{"command", command}, {"executed", true}, {"moved", moved}, {"loadingScreen", screen}, {"cell", after["cell"]},
                    {"seconds", std::round(std::chrono::duration<double>(Clock::now() - start).count() * 10.0) / 10.0}};
        if (!moved && !screen) return {{"error", "Nothing happened: " + command + " (is the cell or world name right?)"}};
        { std::lock_guard l(move->lock); if (move->said.is_object() && move->said.contains("error")) return {{"error", command + ": " + move->said["error"].dump()}}; }
        return out;
    }

    namespace {
    json SetNow(const json& params, std::vector<std::string>& changed) {
        const auto at = params.value("at", std::string()), questId = params.value("quest", std::string()), calm = params.value("calm", std::string());
        const auto hour = Num(params, "hour"), stage = Num(params, "stage"), distance = Num(params, "distance"), angle = Num(params, "angle");
        const bool use = params.value("use", false);
        const double wait = std::clamp(params.value("waitSeconds", 20.0), 1.0, 60.0);
        if (hour && (*hour < 0.0f || *hour >= 24.0f)) return {{"error", "hour must be 0 to 23.99"}};
        if (!calm.empty() && calm != "on" && calm != "off") return {{"error", "calm must be on or off"}};
        if (stage && questId.empty()) return {{"error", "stage needs quest"}};
        if (use && at.empty()) return {{"error", "use needs at"}};
        if (EventSystem::LoadingScreenActive()) return {{"error", "A loading screen is open"}};

        // everything is looked up before anything changes
        json r = OnGame([&]() -> json {
            auto* p = RE::PlayerCharacter::GetSingleton();
            if (!p || !p->GetParentCell()) return {{"error", "No game is loaded"}};
            if (!questId.empty() && !FindQuest(questId)) return {{"error", "Quest not found: " + questId}};
            if (!at.empty()) {
                auto* ref = FindRef(at);
                if (!ref || ref == p) return {{"error", "Reference not found: " + at}};
                if (ref->IsDisabled() || ref->IsDeleted()) return {{"error", "This reference is disabled or deleted: " + at}};
            }
            return json::object();
        });
        if (r.contains("error")) return r;

        json out;
        if (!calm.empty()) {
            r = OnGame([on = calm == "on"]() { return Calm(on); });
            if (r.contains("error")) return r;
            out["calm"] = r;
            changed.push_back("calm");
        }
        if (!at.empty()) {
            OnGame([&]() -> json { RE::PlayerCharacter::GetSingleton()->MoveTo(FindRef(at)); return json::object(); });
            changed.push_back("the player's place");
            std::this_thread::sleep_for(400ms);
            if (r = WaitReady(wait); r["ready"] != true) return {{"error", "The place did not finish loading in time"}};
            r = OnGame([&]() -> json {
                auto* p = RE::PlayerCharacter::GetSingleton();
                auto* ref = FindRef(at);
                if (!p || !ref || !ref->Get3D()) return {{"error", "The reference has no 3D after the move: " + at}};
                auto* base = ref->GetBaseObject();
                const bool furniture = base && base->Is(RE::FormType::Furniture);
                // people are met from the front; a work table is used from its back (its marker sits at local -Y)
                const float turn = angle ? *angle / 57.29578f : furniture ? 3.14159265f : 0.0f;
                const float h = ref->GetAngleZ() + turn, d = distance ? std::clamp(*distance, 10.0f, 2000.0f) : 100.0f;
                const auto o = ref->GetPosition();
                p->SetPosition(RE::NiPoint3{ o.x + std::sin(h) * d, o.y + std::cos(h) * d, o.z + 8.0f }, true);
                p->SetRotationZ(std::fmod(h + 3.14159265f, 6.2831853f));
                p->SetRotationX(0.0f);
                json s = {{"refId", at}, {"distance", d}};
                if (furniture)
                    if (auto* lists = RE::ProcessLists::GetSingleton())
                        for (auto& a : lists->highActorHandles)
                            if (auto who = a.get(); who && who.get() != p && who->GetOccupiedFurniture().get().get() == ref)
                                s["inUseBy"] = {{"refId", std::format("{:08X}", who->GetFormID())}, {"name", Helpers::Utf8(who->GetName())}};
                return s;
            });
            if (r.contains("error")) return r;
            out["standingAt"] = r;
        }
        if (hour) {
            r = OnGame([&]() -> json {
                auto* c = RE::Calendar::GetSingleton();
                if (!c || !c->gameHour) return {{"error", "The calendar is not ready"}};
                const float was = c->gameHour->value;
                c->gameHour->value = *hour;
                return {{"was", std::round(was * 100.0) / 100.0}, {"now", std::round(*hour * 100.0) / 100.0}};
            });
            if (r.contains("error")) return r;
            out["hour"] = r;
            changed.push_back("the hour");
        }
        if (!questId.empty()) {
            const json was = OnGame([&]() { return QuestNow(FindQuest(questId)); });
            if (stage) {
                const int want = static_cast<int>(*stage);
                OnGame([&]() -> json { return Helpers::ExecuteConsoleCommand(std::format("setstage {:08X} {}", FindQuest(questId)->GetFormID(), want)); });
                changed.push_back("the quest");
                json now;
                for (int i = 0; i < 30; ++i) {   // the stage is set at once, its scripts may take a moment
                    now = OnGame([&]() { return QuestNow(FindQuest(questId)); });
                    if (now["stage"] == want) break;
                    std::this_thread::sleep_for(100ms);
                }
                out["quest"] = {{"was", was}, {"now", now}};
                if (now["stage"] != want) return {{"error", std::format("The quest is at stage {} after setstage {}: the stage may not exist, or a script moved it on", now["stage"].get<int>(), want)}};
            } else {
                out["quest"] = {{"now", was}};
            }
        }
        r = WaitReady(wait);
        for (auto& [k, v] : r.items()) out[k] = v;
        if (r["ready"] != true) return {{"error", std::format("Not ready after {} s (objects still loading: {})", wait, r["objects"].get<int>())}};
        if (calm == "on") out["calm"]["fightsStopped"] = out["calm"].value("fightsStopped", 0) + OnGame([]() -> json { return {{"n", StopFights()}}; })["n"].get<int>();
        if (use) {
            if (out["standingAt"].contains("inUseBy")) return {{"error", "Someone is using it: " + out["standingAt"]["inUseBy"]["name"].get<std::string>() + " " + out["standingAt"]["inUseBy"]["refId"].get<std::string>()}};
            auto open = []() {
                return OnGame([]() -> json {
                    json m = json::array();
                    auto* ui = RE::UI::GetSingleton();
                    for (const char* n : { "Crafting Menu", "ContainerMenu", "Dialogue Menu", "Book Menu", "Lockpicking Menu", "MessageBoxMenu", "Sleep/Wait Menu", "BarterMenu" })
                        if (ui && ui->IsMenuOpen(n)) m.push_back(n);
                    return {{"m", m}};
                })["m"];
            };
            std::this_thread::sleep_for(800ms);   // the character lands first
            if (const json before = open(); !before.empty()) return {{"error", "A menu is open already: " + before.dump()}};
            json menus = json::array();
            // a work table opens its menu after the character has walked up to it, and can drop out of it again just after a move
            // (seen at the enchanter): it counts as open when it is still there a moment later, and gets a second try
            // only furniture: a door or a lever used twice is back where it was
            const bool table = OnGame([&]() -> json { auto* ref = FindRef(at); return {{"t", ref && ref->GetBaseObject() && ref->GetBaseObject()->Is(RE::FormType::Furniture)}}; })["t"] == true;
            for (int tries = 0; tries < (table ? 2 : 1) && menus.empty() && !EventSystem::LoadingScreenActive(); ++tries) {
                r = OnGame([&]() -> json {
                    auto* ref = FindRef(at);
                    if (auto* lists = RE::ProcessLists::GetSingleton(); table && ref && lists)
                        for (auto& a : lists->highActorHandles)
                            if (auto who = a.get(); who && !who->IsPlayerRef() && who->GetOccupiedFurniture().get().get() == ref) return {{"error", std::string("Someone sat down at it: ") + who->GetName()}};
                    return {{"took", ref && ref->ActivateRef(RE::PlayerCharacter::GetSingleton(), 0, nullptr, 0, false)}};
                });
                if (r.contains("error")) return r;
                changed.push_back("used the object");
                for (int i = 0; i < 50 && menus.empty() && !EventSystem::LoadingScreenActive(); ++i) {
                    std::this_thread::sleep_for(150ms);
                    menus = open();
                }
                if (menus.empty()) continue;
                std::this_thread::sleep_for(1500ms);
                menus = open();
            }
            out["used"] = {{"activated", r["took"]}, {"opened", menus}};
            if (menus.empty()) {   // a door leads somewhere else: that place has to be there too
                r = WaitReady(wait);
                if (r["ready"] != true) return {{"error", "What the object started did not finish in time"}};
                out["objects"] = r["objects"];
            }
        }
        return out;
    }
    }

    json Set(const json& params) {
        std::vector<std::string> changed;
        json r;
        try { r = SetNow(params, changed); } catch (const std::exception& e) { r = {{"error", e.what()}}; }
        if (r.contains("error") && !changed.empty()) {   // nothing is taken back, so it is said
            std::string s;
            for (auto& c : changed) s += (s.empty() ? "" : ", ") + c;
            r["error"] = r["error"].get<std::string>() + ". Already changed: " + s;
        }
        return r;
    }
}
