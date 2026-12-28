#include "MenuControl.h"
#include "Helpers.h"
#include "McmBackup.h"
#include "TaskQueue.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <SKSE/Translation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

// KEYS: a key press is an InputEvent with the name of the control the key is bound to, sent out by BSInputDeviceManager. The name is
// looked up in the ControlMap: the open contexts from the top down, controls that are switched off left out, so a key means what it
// would mean if it were pressed.
// MENUS: every list, the vanilla BSScrollingList and SkyUI's BasicList alike, answers entryList / selectedIndex /
// doSetSelectedIndex(i) and onItemPress(), which is what the Enter key calls. Lists are found by looking for those members,
// so a restyled or mod-made Scaleform menu works too. Menus drawn by a mod itself (ImGui, web UI) have no lists to read.
// DIALOGUE: DialogueMenu.onItemSelect() is what its number keys call.

namespace Conduit::MenuControl {
    namespace {
        using namespace std::chrono_literals;
        using Clock = std::chrono::steady_clock;

        std::string Lower(std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        json OnGame(std::function<json()> f) { return TaskQueue::RunOnGameThread(std::move(f)); }

        // A message box is only ever answered on purpose, through its own read-first command.
        bool BoxOpen() {
            auto* ui = RE::UI::GetSingleton();
            return ui && ui->IsMenuOpen(RE::MessageBoxMenu::MENU_NAME);
        }
        const char* kBox = "A message box is open. Read it with read_message_box and answer it with answer_message_box";

        std::string NotNow() {
            auto* ui = RE::UI::GetSingleton();
            if (!ui) return "The game's menus are not ready";
            if (ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) return "A loading screen is open";
            if (BoxOpen()) return kBox;
            return {};
        }

        // ---------------------------------------------------------------- keys

        struct Button { RE::INPUT_DEVICE device; std::uint32_t id; };

        std::optional<Button> ParseKey(const std::string& raw) {
            const std::string k = Lower(raw);
            static const std::unordered_map<std::string, std::uint32_t> keys = {
                {"esc", 0x01}, {"escape", 0x01}, {"minus", 0x0C}, {"-", 0x0C}, {"equals", 0x0D}, {"=", 0x0D}, {"backspace", 0x0E}, {"tab", 0x0F},
                {"[", 0x1A}, {"]", 0x1B}, {"enter", 0x1C}, {"return", 0x1C}, {"ctrl", 0x1D}, {"lctrl", 0x1D}, {";", 0x27}, {"'", 0x28}, {"tilde", 0x29},
                {"`", 0x29}, {"console", 0x29}, {"shift", 0x2A}, {"lshift", 0x2A}, {"\\", 0x2B}, {",", 0x33}, {".", 0x34}, {"/", 0x35}, {"rshift", 0x36},
                {"alt", 0x38}, {"lalt", 0x38}, {"space", 0x39}, {"spacebar", 0x39}, {"capslock", 0x3A}, {"num7", 0x47}, {"num8", 0x48}, {"num9", 0x49},
                {"num4", 0x4B}, {"num5", 0x4C}, {"num6", 0x4D}, {"num1", 0x4F}, {"num2", 0x50}, {"num3", 0x51}, {"num0", 0x52}, {"numenter", 0x9C},
                {"rctrl", 0x9D}, {"ralt", 0xB8}, {"home", 0xC7}, {"up", 0xC8}, {"pageup", 0xC9}, {"left", 0xCB}, {"right", 0xCD}, {"end", 0xCF},
                {"down", 0xD0}, {"pagedown", 0xD1}, {"insert", 0xD2}, {"delete", 0xD3}, {"f11", 0x57}, {"f12", 0x58} };
            static const std::unordered_map<std::string, std::uint32_t> mouse = {
                {"mouse1", 0}, {"leftclick", 0}, {"mouse2", 1}, {"rightclick", 1}, {"mouse3", 2}, {"mouse4", 3}, {"mouse5", 4}, {"wheelup", 8}, {"wheeldown", 9} };
            if (auto it = keys.find(k); it != keys.end()) return Button{ RE::INPUT_DEVICE::kKeyboard, it->second };
            if (auto it = mouse.find(k); it != mouse.end()) return Button{ RE::INPUT_DEVICE::kMouse, it->second };
            if (k.size() == 1) {
                static constexpr std::string_view rows[] = { "1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm" };
                static constexpr std::uint32_t first[] = { 0x02, 0x10, 0x1E, 0x2C };
                for (int r = 0; r < 4; ++r)
                    if (auto at = rows[r].find(k[0]); at != std::string_view::npos) return Button{ RE::INPUT_DEVICE::kKeyboard, first[r] + static_cast<std::uint32_t>(at) };
            }
            if (k.size() >= 2 && k[0] == 'f' && k.find_first_not_of("0123456789", 1) == std::string::npos)
                if (const int n = std::atoi(k.c_str() + 1); n >= 1 && n <= 10) return Button{ RE::INPUT_DEVICE::kKeyboard, 0x3Au + n };
            return std::nullopt;
        }

        // CommonLib's ControlMap is one context short for 1.6 (the Creations menu), so everything after its context table sits 8
        // bytes later than its fields say (Helpers.h). Read by offset; the field crashed.
        std::uint32_t Shift() { return Helpers::ControlMapShift(); }
        const RE::BSTArray<std::uint32_t>& Contexts(RE::ControlMap* map) {
            return *reinterpret_cast<const RE::BSTArray<std::uint32_t>*>(reinterpret_cast<std::byte*>(map) + offsetof(RE::ControlMap, contextPriorityStack) + Shift());
        }
        bool TakingText(RE::ControlMap* map) {
            return *reinterpret_cast<const std::int8_t*>(reinterpret_cast<std::byte*>(map) + offsetof(RE::ControlMap, textEntryCount) + Shift()) != 0;
        }

        // the control a key stands for right now; empty when it has none
        const char* NameFor(RE::ControlMap* map, const Button& b) {
            constexpr std::uint32_t kNoGroup = 0xFFFFFFFF;   // quick save, screenshot: never switched off
            const auto enabled = *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<std::byte*>(map) + offsetof(RE::ControlMap, enabledControls) + Shift());
            const auto& contexts = Contexts(map);
            const bool typing = TakingText(map) && b.device == RE::INPUT_DEVICE::kKeyboard;   // keys are text then: only the console's still count
            for (std::uint32_t i = contexts.size(); i-- > 0;) {
                const bool quiet = typing && contexts[i] != static_cast<std::uint32_t>(RE::ControlMap::InputContextID::kConsole);
                auto* c = contexts[i] < 17 + Shift() / 8 ? *(map->controlMap + contexts[i]) : nullptr;
                if (!c) continue;
                for (auto& m : c->deviceMappings[static_cast<int>(b.device)]) {
                    const auto group = m.userEventGroupFlag.underlying();
                    if (m.inputKey == b.id && !m.modifier && m.eventID.c_str() && ((enabled & group) == group || group == kNoGroup) && (!quiet || Lower(m.eventID.c_str()) == "console")) return m.eventID.c_str();
                }
            }
            return "";
        }

        // the key bound to a control ("Activate", "Ready Weapon", "Journal"), looked up in the open contexts from the top down. The same key
        // can mean something else in a menu above, or the control can be switched off: such a key is passed over, never pressed for it.
        std::optional<Button> KeyFor(const std::string& control) {
            auto* map = RE::ControlMap::GetSingleton();
            if (!map) return std::nullopt;
            const std::string want = Lower(control);
            const auto& contexts = Contexts(map);
            for (std::uint32_t i = contexts.size(); i-- > 0;) {
                auto* c = contexts[i] < 17 + Shift() / 8 ? *(map->controlMap + contexts[i]) : nullptr;
                if (!c) continue;
                for (auto device : { RE::INPUT_DEVICE::kKeyboard, RE::INPUT_DEVICE::kMouse })
                    for (auto& m : c->deviceMappings[static_cast<int>(device)])
                        if (m.eventID.c_str() && m.inputKey != 0xFF && m.inputKey != 0xFFFF && !m.modifier && Lower(m.eventID.c_str()) == want &&
                            Lower(NameFor(map, { device, m.inputKey })) == want) return Button{ device, m.inputKey };
            }
            return std::nullopt;
        }

        template <class T>
        T* NewEvent(RE::INPUT_DEVICE device, RE::INPUT_EVENT_TYPE type, std::uintptr_t vtable) {
            auto* e = RE::malloc<T>(sizeof(T));
            if (!e) return nullptr;
            std::memset(reinterpret_cast<void*>(e), 0, sizeof(T));
            reinterpret_cast<std::uintptr_t*>(e)[0] = vtable;
            e->device = device;
            e->eventType = type;
            return e;
        }

        RE::InputEvent* Free(RE::InputEvent* e) {   // button events only
            while (e) {
                auto* next = e->next;
                static_cast<RE::ButtonEvent*>(e)->userEvent.~BSFixedString();
                RE::free(e);
                e = next;
            }
            return nullptr;
        }

        // Game thread. One poll's worth of events; the names the game gave them come back.
        json Send(const std::vector<Button>& buttons, float value, float held) {
            auto* devices = RE::BSInputDeviceManager::GetSingleton();
            auto* map = RE::ControlMap::GetSingleton();
            if (!devices || !map) return {{"error", "The game's input is not ready"}};
            RE::InputEvent* head = nullptr;
            RE::InputEvent** tail = &head;
            for (const auto& b : buttons) {
                auto* e = NewEvent<RE::ButtonEvent>(b.device, RE::INPUT_EVENT_TYPE::kButton, RE::VTABLE_ButtonEvent[0].address());
                if (!e) { head = Free(head); break; }   // all of them or none
                e->idCode = b.id;
                new (&e->userEvent) RE::BSFixedString(NameFor(map, b));   // "" when unbound, never null
                e->value = value;
                e->heldDownSecs = held;
                *tail = e;
                tail = &e->next;
            }
            if (!head) return {{"error", "No event could be made"}};
            json names = json::array();
            std::string refused;
            for (auto* e = head; e; e = e->next) {
                const std::string n = static_cast<RE::ButtonEvent*>(e)->userEvent.c_str() ? static_cast<RE::ButtonEvent*>(e)->userEvent.c_str() : "";
                names.push_back(n);
                // only a fresh press can save or load; a release is never held back, or the key would stay down
                if (const auto l = Lower(n); value > 0.0f && held == 0.0f && (l == "quicksave" || l == "quickload")) refused = n;
            }
            if (refused.empty()) devices->SendEvent(&head);
            Free(head);
            if (!refused.empty()) return {{"error", "This key is bound to " + refused + ": use save_game or load_save, which check that it is safe"}};
            return {{"controls", names}};
        }

        // A held key is repeated right behind the game's own poll. PlayerControls forgets the movement keys at every poll, so
        // repeats sent from a task in between were wiped before the player moved: 0 to 3 units instead of 355.
        struct Hold : RE::BSTEventSink<RE::InputEvent*> {
            std::vector<Button> buttons;
            Clock::time_point start;
            std::atomic<bool> on{ false };
            bool sending = false;   // game thread: our own events come through here as well
            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const*, RE::BSTEventSource<RE::InputEvent*>*) override {
                if (!on || sending) return RE::BSEventNotifyControl::kContinue;
                sending = true;
                if (BoxOpen()) on = false;   // the box gets the release only
                else Send(buttons, 1.0f, std::max(std::chrono::duration<float>(Clock::now() - start).count(), 0.001f));
                sending = false;
                return RE::BSEventNotifyControl::kContinue;
            }
        } g_hold;
        std::mutex g_pressing;   // one press at a time

        json SendText(const std::string& text) {
            auto* devices = RE::BSInputDeviceManager::GetSingleton();
            if (!devices) return {{"error", "The game's input is not ready"}};
            std::size_t typed = 0;
            for (const unsigned char c : text) {
                if (BoxOpen()) return {{"error", std::format("{} ({} of {} characters were typed)", kBox, typed, text.size())}};
                auto* e = NewEvent<RE::CharEvent>(RE::INPUT_DEVICE::kKeyboard, RE::INPUT_EVENT_TYPE::kChar, RE::VTABLE_CharEvent[0].address());
                if (!e) return {{"error", "No event could be made"}};
                e->keycode = c;
                RE::InputEvent* head = e;
                devices->SendEvent(&head);
                RE::free(e);
                ++typed;
            }
            return json::object();
        }

        // ---------------------------------------------------------------- Scaleform

        using Value = RE::GFxValue;

        // Everything below reads or calls through a value only when it is one of these: CommonLib just asserts, so a movie that
        // answers with text or nothing would send the engine to a wild address.
        bool Holds(const Value& v) { return v.IsObject() || v.IsDisplayObject() || v.IsArray(); }

        Value Member(const Value& from, const char* name) {
            Value v;
            if (Holds(from)) from.GetMember(name, &v);
            return v;
        }
        bool Do(Value& on, const char* name, const Value* args = nullptr, std::uint32_t n = 0, Value* result = nullptr) {
            return Holds(on) && on.Invoke(name, result, args, n);
        }
        std::uint32_t Count(const Value& list, std::uint32_t most) { return list.IsArray() ? std::min<std::uint32_t>(list.GetArraySize(), most) : 0; }

        std::string Plain(const Value& v) {
            if (!v.IsString() || !v.GetString()) return {};
            auto bare = [](const std::string& s) {   // the menus colour their text with html
                std::string t;
                bool tag = false;
                for (char c : s) {
                    if (c == '<') tag = true;
                    else if (c == '>' && tag) tag = false;
                    else if (!tag) t += c;
                }
                return t;
            };
            std::string out = bare(v.GetString());
            while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
            while (!out.empty() && std::isspace(static_cast<unsigned char>(out.front()))) out.erase(out.begin());
            if (!out.empty() && out[0] == '$') {
                std::string t;
                if (SKSE::Translation::Translate(out, t) && !t.empty()) out = bare(t);
            }
            return Helpers::Utf8(out.c_str());
        }

        json Simple(const Value& v) {
            if (v.IsBool()) return v.GetBool();
            if (v.IsNumber()) {
                const double n = v.GetNumber();
                if (!std::isfinite(n)) return nullptr;
                return n == std::floor(n) && std::fabs(n) < 1e15 ? json(static_cast<std::int64_t>(n)) : json(std::round(n * 10000.0) / 10000.0);
            }
            if (v.IsString()) return Plain(v);
            return nullptr;
        }

        // The parts a menu is made of and the fields its rows have, by the names SkyUI's and the game's own menus give them. Going through
        // every member instead (GFxValue::VisitMembers) has crashed the game here. A menu with other names shows its lists only below parts named here.
        enum class Kind { kClip, kPlain };
        std::vector<std::string> Names(const Value& of, Kind kind) {
            static constexpr const char* parts[] = {
                "AcceptMouseButton", "AdditionalDescription", "BottomBar", "BottomBarInfo", "ButtonRect", "CancelMouseButton",
                "CarryWeightValue", "CategoriesList", "CategoryList_mc", "ConfigPanelFader", "ConfirmPanel", "ConfirmTextField",
                "CurrentTime", "DamageValue", "DateText", "DaysText", "DearDiaryText", "EnchantingSlider_mc", "HelpListPanel",
                "HelpList_mc", "HelpTitleText", "HoursText", "InventoryLists", "InventoryLists_mc", "ItemCardMenu", "ItemCard_mc",
                "ItemList", "ItemText", "ItemTextField", "ItemValueText", "ItemWeightText", "ItemsList", "LevelMeterRect",
                "LevelNumberLabel", "List_mc", "LocalMapMenu", "LocationFinder_mc", "MappingList", "Menu", "MenuDescription", "MenuHolder",
                "MenuName", "Menu_mc", "MessageMenu", "Multiplier", "OptionsLists", "OptionsListsPanel", "Page_mc", "PanelRect",
                "PlayerGoldValue", "QuantitySlider_mc", "QuestJournalFader", "QuestionInstance", "QuestsFader", "QuestsTab",
                "SaveLoadListHolder", "SettingsList", "SkillLevelCurrent", "SkillLevelLabel", "SleepWaitMenu_mc", "StatsFader",
                "StatsList_mc", "StatsTab", "SystemFader", "SystemTab", "TextInputMenu", "TitleList_mc", "VendorGoldValue", "VersionText",
                "WeaponDamageLabel", "WeaponDamageValue", "WeaponValueLable", "WeaponWeightLabel", "_acceptButton", "_cancelButton",
                "background", "bottomBar", "bottomBar_mc", "btnAid", "btnAll", "btnGear", "btnMagic", "btnShout", "buttonPanel",
                "buttonPanelL", "categoryLabel", "categoryList", "colorDialog", "configPanel", "contentHolder", "decorTitle", "dialog",
                "effectsList", "groupButtonFader", "groupButtonHolder", "headerText", "inventoryLists", "itemCard", "itemCardFadeHolder",
                "itemList", "itemsList", "leftLabel", "list", "locationFinder", "menuList", "modListFader", "modListPanel",
                "modsNumberText", "navPanel", "objectiveList", "objectivesHeader", "optionDialog", "optionsList", "optionsPanel",
                "panelContainer", "perkList", "playerInfoCard", "questDescriptionText", "questTitleText", "rightLabel", "searchWidget",
                "sliderDialog", "subListFader", "tabBar", "textField", "textHolder", "titlebar",
            };
            static constexpr const char* fields[] = {
                "active", "actorValue", "align", "archetype", "area", "armor", "bDontHide", "baseDamage", "baseId", "bestInClass",
                "bipedSlots", "bipedSlotsDisplay", "cardName", "castTime", "castType", "completed", "count", "critDamage", "damage",
                "delayTime", "deliveryType", "description", "disabled", "divider", "duration", "effectFlags", "effectName", "enabled",
                "equipSlot", "equipState", "failed", "favorite", "filterFlag", "filteredIndex", "flag", "flags", "formID", "formId",
                "formType", "hotkey", "iconColor", "iconLabel", "iconSource", "id", "index", "infoArmor", "infoBaseDamage", "infoCastLevel",
                "infoDamage", "infoReach", "infoSchoolName", "infoSpeed", "infoSpellCost", "infoStagger", "infoTotalValue", "infoValue",
                "instance", "isEnchanted", "isEquipped", "isPoisoned", "isStealing", "isStolen", "itemId", "itemIndex", "magnitude",
                "mainHandFlag", "mainPartMask", "material", "materialDisplay", "maxRange", "minRange", "modIndex", "modName",
                "negativeEffect", "offHandFlag", "pageIndex", "pageName", "partMask", "priority", "reach", "resistance", "savedItemIndex",
                "school", "skillLevel", "speed", "spellCostDisplay", "spellName", "spellType", "stagger", "strEffects", "subType",
                "subTypeDisplay", "text", "timeIndex", "trueCost", "type", "value", "weaponType", "weight", "weightClass",
                "weightClassDisplay",
            };
            std::vector<std::string> out;
            if (!Holds(of)) return out;
            for (const char* n : kind == Kind::kClip ? std::span<const char* const>(parts) : std::span<const char* const>(fields))
                if (of.HasMember(n)) out.emplace_back(n);
            if (kind == Kind::kClip)   // numbered ones: the favourites' groups, a dialog's buttons
                for (const char* stem : { "btnGroup", "button" })
                    for (int i = 0; i < 10; ++i)
                        if (auto n = stem + std::to_string(i); of.HasMember(n.c_str())) out.push_back(std::move(n));
            return out;
        }

        struct List { std::string path; Value object; };
        struct Seen {
            std::vector<List> lists;
            std::vector<std::string> texts;
            std::unordered_set<std::string> paths;
            std::size_t nodes = 0;
        };

        void Walk(Value& node, const std::string& way, int depth, Seen& seen) {
            if (depth > 12 || ++seen.nodes > 6000 || !node.IsDisplayObject()) return;
            // a clip can be reached through several variables; its own path tells them apart (the root has none)
            const Value target = Member(node, "_target");
            std::string path = target.IsString() && target.GetString() ? target.GetString() : "";
            if (path.empty()) path = way;
            if (!seen.paths.insert(path).second) return;
            const Value visible = Member(node, "_visible");
            if (visible.IsBool() && !visible.GetBool()) return;
            if (const Value alpha = Member(node, "_alpha"); alpha.IsNumber() && alpha.GetNumber() <= 0.0) return;
            if (const Value text = Member(node, "text"); text.IsString()) {
                if (auto s = Plain(text); !s.empty()) seen.texts.push_back(std::move(s));
                return;
            }
            if (Member(node, "entryList").IsArray() && Member(node, "selectedIndex").IsNumber()) {
                seen.lists.push_back({ path, node });
                return;   // what is below are its own rows
            }
            std::vector<std::pair<std::string, Value>> children;
            for (auto& n : Names(node, Kind::kClip)) {
                if (n == "_parent" || n == "_root" || n == "_global" || n.starts_with("_level")) continue;
                if (Value v = Member(node, n.c_str()); v.IsDisplayObject()) children.emplace_back(std::move(n), std::move(v));
            }
            for (auto& c : children) Walk(c.second, way + "/" + c.first, depth + 1, seen);
        }

        RE::GPtr<RE::GFxMovieView> Movie(std::string_view menu) {
            auto* ui = RE::UI::GetSingleton();
            auto m = ui && ui->IsMenuOpen(menu) ? ui->GetMenu(menu) : RE::GPtr<RE::IMenu>{};
            return m ? m->uiMovie : RE::GPtr<RE::GFxMovieView>{};
        }

        Seen Look(RE::GFxMovieView& movie) {
            Seen seen;
            Value root;
            if (movie.GetVariable(&root, "_root")) Walk(root, "", 0, seen);
            return seen;
        }

        std::vector<std::string> OpenMenus() {
            std::vector<std::pair<int, std::string>> found;
            auto* ui = RE::UI::GetSingleton();
            if (!ui) return {};
            for (const auto& item : ui->menuMap) {
                const auto& menu = item.second.menu;
                if (!menu || !menu->OnStack() || menu->AlwaysOpen() || !item.first.c_str()) continue;
                const std::string n = item.first.c_str();
                if (n == "Cursor Menu" || n == "HUD Menu" || n == "Fader Menu" || n == "Mist Menu") continue;
                found.emplace_back(menu->depthPriority, n);
            }
            std::sort(found.begin(), found.end(), [](auto& a, auto& b) { return a.first > b.first; });   // topmost first
            std::vector<std::string> out;
            for (auto& f : found) out.push_back(std::move(f.second));
            return out;
        }

        std::string EntryText(const Value& entry) {
            for (const char* k : { "text", "label", "name", "caption" })
                if (auto s = Plain(Member(entry, k)); !s.empty()) return s;
            return {};
        }

        bool Shown(Value& list, int index) {   // SkyUI: a row the current filter or tab hides has no place in the list's own order
            Value place, arg(static_cast<double>(index));
            if (!Do(list, "getListEnumIndex", &arg, 1, &place)) return true;
            return place.IsNumber() ? place.GetNumber() >= 0 : !list.HasMember("listEnumeration");
        }

        bool Off(const Value& entry) {   // an entry its menu shows but does not take
            const Value on = Member(entry, "enabled");
            if (on.IsBool() && !on.GetBool()) return true;
            const Value flags = Member(entry, "flags");   // an MCM option's own flag
            return Member(entry, "optionType").IsNumber() && flags.IsNumber() && (static_cast<int>(flags.GetNumber()) & 1);
        }

        json ReadList(List& l, const std::string& match, int limit, bool detail) {
            json out = {{"list", l.path}, {"selected", Simple(Member(l.object, "selectedIndex"))}};
            const Value entries = Member(l.object, "entryList");
            json rows = json::array();
            std::size_t hidden = 0, more = 0;
            const auto n = Count(entries, 5000);
            for (std::uint32_t i = 0; i < n; ++i) {
                Value e;
                if (!entries.GetElement(i, &e)) continue;
                const std::string text = EntryText(e);
                if (!match.empty() && Lower(text).find(match) == std::string::npos) continue;
                if (!Shown(l.object, static_cast<int>(i))) { ++hidden; continue; }
                if (rows.size() >= static_cast<std::size_t>(limit)) { ++more; continue; }
                json row = {{"i", i}, {"text", text}};
                if (detail) {
                    for (auto& name : Names(e, Kind::kPlain)) {
                        if (row.contains(name)) continue;
                        if (json s = Simple(Member(e, name.c_str())); !s.is_null() && s != "") row[name] = std::move(s);
                    }
                } else if (const Value option = Member(e, "optionType"); option.IsNumber()) {   // an MCM option (SKI_ConfigBase)
                    static constexpr const char* kinds[] = { "empty", "header", "text", "toggle", "slider", "menu", "color", "key", "input" };
                    const int kind = static_cast<int>(option.GetNumber());
                    if (kind == 0) continue;
                    row["kind"] = kind > 0 && kind < 9 ? kinds[kind] : std::to_string(kind);
                    const Value number = Member(e, "numValue");
                    std::string shown = Plain(Member(e, "strValue"));
                    if (kind == 3) row["value"] = number.IsNumber() && number.GetNumber() != 0;
                    else if (kind == 4 || kind == 6 || kind == 7) {
                        row["value"] = Simple(number);
                        if (!shown.empty() && shown.find('{') != std::string::npos) row["format"] = shown;
                    } else if (kind != 1) row["value"] = shown;
                    if (const Value flags = Member(e, "flags"); flags.IsNumber() && (static_cast<int>(flags.GetNumber()) & 1)) row["enabled"] = false;
                } else {
                    for (const char* k : { "count", "value", "strValue", "numValue", "equipState" })
                        if (json s = Simple(Member(e, k)); !s.is_null() && s != "" && s != 0) row[k] = std::move(s);
                    if (const Value on = Member(e, "enabled"); on.IsBool() && !on.GetBool()) row["enabled"] = false;
                }
                rows.push_back(std::move(row));
            }
            out["entries"] = std::move(rows);
            if (hidden) out["hiddenByFilter"] = hidden;
            if (more) out["notShown"] = more;
            return out;
        }

        json ReadAll(const std::string& menu, const std::string& match, int limit, bool detail, bool texts) {
            json out = {{"openMenus", OpenMenus()}};
            json menus = json::array();
            for (const auto& name : menu.empty() ? OpenMenus() : std::vector<std::string>{ menu }) {
                auto movie = Movie(name);
                if (!movie) {
                    if (!menu.empty()) return {{"error", "This menu is not open, or it is not a Scaleform menu: " + menu}, {"openMenus", OpenMenus()}};
                    continue;
                }
                auto seen = Look(*movie);
                json m = {{"menu", name}, {"lists", json::array()}};
                if (seen.lists.empty()) m["note"] = std::format("no visible list ({} parts looked at)", seen.nodes);
                for (auto& l : seen.lists) m["lists"].push_back(ReadList(l, match, limit, detail));
                if (texts) {
                    if (seen.texts.size() > 80) seen.texts.resize(80);
                    m["texts"] = seen.texts;
                }
                menus.push_back(std::move(m));
            }
            out["menus"] = std::move(menus);
            if (BoxOpen()) out["messageBox"] = kBox;
            return out;
        }

        // ---------------------------------------------------------------- dialogue

        constexpr const char* kStates[] = { "greeting", "choose", "speaking", "changing" };

        struct Talk { bool open = false, known = false, ready = false, box = false, other = false; int state = -1; std::string line; json all; };

        json Id(const RE::TESForm* f) { return f ? json(std::format("{:08X}", f->GetFormID())) : json(nullptr); }

        Talk ReadTalk() {
            Talk t;
            t.box = BoxOpen();
            auto movie = Movie(RE::DialogueMenu::MENU_NAME);
            t.open = movie != nullptr;
            t.all = {{"open", t.open}};
            if (t.open)
                for (auto& m : OpenMenus())   // a shop, a trainer, an inventory: the talk goes on when that is closed
                    if (m != RE::DialogueMenu::MENU_NAME && m != RE::MessageBoxMenu::MENU_NAME) { t.other = true; t.all["otherMenu"] = m; break; }
            if (t.box) t.all["messageBox"] = kBox;
            auto* topics = RE::MenuTopicManager::GetSingleton();
            if (!t.open || !topics) return t;
            if (auto who = topics->speaker.get()) t.all["speaker"] = {{"refId", Id(who.get())}, {"name", Helpers::Utf8(who->GetName())}};
            Value menu;
            movie->GetVariable(&menu, "_root.DialogueMenu_mc");
            const Value state = Member(menu, "eMenuState");
            t.known = state.IsNumber();
            if (!t.known) {
                t.all["note"] = "This list's dialogue menu is not one Conduit knows: use read_menu and press_key";
            } else {
                t.state = static_cast<int>(state.GetNumber());
                t.all["state"] = t.state >= 0 && t.state < 4 ? kStates[t.state] : "?";
                const Value ready = Member(menu, "bAllowProgress");
                t.ready = ready.IsBool() && ready.GetBool();
                t.line = Plain(Member(Member(menu, "SubtitleText"), "text"));
                if (!t.line.empty()) t.all["saying"] = t.line;
                if (topics->currentTopicInfo) t.all["infoId"] = Id(topics->currentTopicInfo);
            }
            // the shown list, matched to the game's own topics by their place and checked by text
            std::vector<RE::MenuTopicManager::Dialogue*> own;
            if (topics->dialogueList)
                for (auto* d : *topics->dialogueList) if (d && own.size() < 200) own.push_back(d);
            const Value entries = Member(Member(menu, "TopicList"), "entryList");
            json rows = json::array();
            auto same = [](RE::MenuTopicManager::Dialogue* d, const std::string& shown) {
                std::string s = Helpers::Utf8(d->topicText.c_str());
                while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
                while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
                return !s.empty() && s == shown;
            };
            for (std::uint32_t i = 0; i < Count(entries, 200); ++i) {
                Value e;
                if (!entries.GetElement(i, &e)) continue;
                json row = {{"i", i}, {"text", EntryText(e)}};
                if (const Value fresh = Member(e, "topicIsNew"); fresh.IsBool()) row["new"] = fresh.GetBool();
                // the game's own topic with exactly this text; its place only decides between equal ones, because the menu can
                // start counting later than the list does
                const std::string shown = row["text"].get<std::string>();
                RE::MenuTopicManager::Dialogue* d = nullptr;
                std::size_t equal = 0;
                for (auto* o : own) if (same(o, shown)) { d = o; ++equal; }
                if (equal > 1) {
                    const Value at = Member(e, "topicIndex");
                    const double k = at.IsNumber() ? at.GetNumber() : -1.0;
                    d = k >= 0 && k < static_cast<double>(own.size()) && k == std::floor(k) && same(own[static_cast<std::size_t>(k)], shown) ? own[static_cast<std::size_t>(k)] : nullptr;
                }
                if (d) {
                    row["topicId"] = Id(d->parentTopic);
                    row["infoId"] = Id(d->parentTopicInfo);
                    if (d->parentQuest) row["quest"] = Helpers::EditorId(d->parentQuest);
                }
                rows.push_back(std::move(row));
            }
            t.all["topics"] = std::move(rows);
            return t;
        }

        // as the number keys do: with the list up it picks the selected topic, while someone speaks it skips the line
        bool Progress(bool force) {
            auto movie = Movie(RE::DialogueMenu::MENU_NAME);
            Value menu;
            if (!movie || !movie->GetVariable(&menu, "_root.DialogueMenu_mc") || !menu.IsDisplayObject()) return false;
            if (force) menu.SetMember("bAllowProgress", Value(true));
            return Do(menu, "onItemSelect");
        }

        // Follow the talk until topics can be chosen or it ends, writing down each line said. skip = cut lines short once they may be.
        json Follow(json& lines, double seconds, bool skip) {
            const auto end = Clock::now() + std::chrono::duration<double>(seconds);
            std::string last;
            json now;
            bool first = true;
            while (true) {
                json step = OnGame([skip, last, first]() -> json {
                    Talk t = ReadTalk();
                    json r = {{"all", t.all}};
                    if (!t.open || t.box || t.other || !t.known) { r["done"] = true; return r; }
                    // with the choice already up, the text still shown is an old line
                    if (!t.line.empty() && t.line != last && !(first && t.state == 1)) r["line"] = {{"text", t.line}, {"infoId", t.all.value("infoId", json(nullptr))}};
                    if (t.state == 1) { r["done"] = true; return r; }
                    // a line is read before it is cut, and only once the menu itself would allow it
                    if (skip && t.ready && (t.state == 0 || t.state == 2) && t.line == last) Progress(false);
                    return r;
                });
                now = step["all"];
                first = false;
                if (step.contains("line")) { last = step["line"]["text"]; lines.push_back(step["line"]); }
                if (step.value("done", false)) return now;
                if (Clock::now() > end) { now["stillTalking"] = true; return now; }
                std::this_thread::sleep_for(60ms);
            }
        }

        // the index of the entry a text names: the whole text first, then a part of it; two different hits are an error
        json PickByText(const std::vector<std::pair<int, std::string>>& rows, const std::string& text) {
            const std::string want = Lower(text);
            for (int pass = 0; pass < 2; ++pass) {
                std::vector<const std::pair<int, std::string>*> hits;
                for (auto& r : rows) {
                    const auto have = Lower(r.second);
                    if (pass == 0 ? have == want : have.find(want) != std::string::npos) hits.push_back(&r);
                }
                if (hits.size() == 1) return hits[0]->first;
                if (hits.size() > 1) {
                    json which = json::array();
                    for (auto* h : hits) which.push_back({{"i", h->first}, {"text", h->second}});
                    return {{"error", "More than one entry matches \"" + text + "\": give index"}, {"matches", which}};
                }
            }
            return {{"error", "No entry matches \"" + text + "\""}};
        }

        std::string ErrorText(const json& e) {   // the pipe's error is one string, so what helps goes into it
            std::string s = e.value("error", std::string("failed"));
            for (const char* k : { "matches", "lists", "openMenus", "topics" }) if (e.contains(k)) s += "; " + std::string(k) + ": " + e[k].dump(-1, ' ', false, json::error_handler_t::replace);
            return s;
        }
        // An MCM is open: SkyUI's config panel inside the journal, faded in
        bool McmOpen() {
            auto movie = Movie(RE::JournalMenu::MENU_NAME);
            Value panel;
            if (!movie || !movie->GetVariable(&panel, "_root.ConfigPanelFader.configPanel") || !panel.IsDisplayObject()) return false;
            auto seen = Look(*movie);
            return std::any_of(seen.lists.begin(), seen.lists.end(), [](auto& l) { return l.path.find("configPanel") != std::string::npos; });
        }
        // the settings files are copied (on this thread) before the first press in an MCM
        json GuardMcm() { return OnGame([]() -> json { return {{"mcm", McmOpen()}}; })["mcm"] == true ? McmBackup::Ensure() : json::object(); }

        json Fail(const json& e) { return {{"error", ErrorText(e)}}; }
    }

    namespace Input {
        std::optional<Key> Find(const std::string& key, const std::string& control) {
            const auto b = key.empty() ? KeyFor(control) : ParseKey(key);
            return b ? std::optional(Key{ static_cast<int>(b->device), b->id }) : std::nullopt;
        }
        json Send(const std::vector<Key>& keys, float value, float held) {
            std::vector<Button> buttons;
            for (auto& k : keys) buttons.push_back({ static_cast<RE::INPUT_DEVICE>(k.device), k.id });
            return MenuControl::Send(buttons, value, held);
        }
        std::string NotNow() { return MenuControl::NotNow(); }
        json Guard() { return GuardMcm(); }
        std::mutex& Lock() { return g_pressing; }
    }

    json PressKey(const json& params) {
        const auto key = params.value("key", std::string()), control = params.value("control", std::string()), text = params.value("text", std::string());
        if ((!key.empty()) + (!control.empty()) + (!text.empty()) != 1) return {{"error", "Give one of key, control or text"}};
        const int times = std::clamp(params.value("times", 1), 1, 50);
        const int hold = std::clamp(params.value("holdMs", 60), 30, 10000);
        if (auto why = Helpers::NeedsAE(); !why.empty()) return {{"error", why}};
        json guard = GuardMcm();
        if (guard.contains("error")) return guard;

        if (!text.empty()) {
            for (const unsigned char c : text) if (c < 32 || c > 126) return {{"error", "text takes plain characters only"}};
            json r = OnGame([text]() -> json {
                if (auto why = NotNow(); !why.empty()) return {{"error", why}};
                auto* map = RE::ControlMap::GetSingleton();
                if (RE::UI::GetSingleton()->IsMenuOpen(RE::Console::MENU_NAME)) return {{"error", "The console is open: use execute_console_command, which checks the command"}};
                if (!map || !TakingText(map)) return {{"error", "Nothing is taking text: open the text field first"}};
                return SendText(text);
            });
            if (r.contains("error")) return r;
            return {{"typed", text}};
        }

        std::vector<Button> buttons;
        if (!key.empty()) {
            std::string part;
            for (std::size_t i = 0; i <= key.size(); ++i) {
                if (i < key.size() && (key[i] != '+' || part.empty())) { part += key[i]; continue; }
                auto b = ParseKey(part);
                if (!b) return {{"error", "Unknown key: " + part + ". Letters, digits, f1-f12, enter, esc, tab, space, arrows, shift, ctrl, alt, home, end, pageup, pagedown, num0-num9, mouse1-mouse5, wheelup, wheeldown; join with +"}};
                for (auto& o : buttons) if (o.device == b->device && o.id == b->id) return {{"error", "The same key twice: " + key}};
                buttons.push_back(*b);
                part.clear();
            }
        }
        std::lock_guard pressing(g_pressing);
        json controls;
        bool down = false;
        for (int n = 0; n < times; ++n) {
            if (n) guard = GuardMcm();   // an earlier press may have opened the MCM
            if (guard.contains("error")) return guard;
            json r = OnGame([&]() -> json {
                if (auto why = NotNow(); !why.empty()) return {{"error", why}};
                if (!control.empty()) {   // every time: the press before may have opened a menu where the key means something else
                    buttons.clear();
                    auto b = KeyFor(control);
                    if (!b) return {{"error", "No key does this here (not bound, switched off, or its key means something else in the open menu): " + control + " (names as in controlmap.txt: Activate, Journal, Tween Menu, Accept, Cancel, XButton ...)"}};
                    buttons.push_back(*b);
                }
                json sent = Send(buttons, 1.0f, 0.0f);
                if (!sent.contains("error")) {
                    g_hold.buttons = buttons;
                    g_hold.start = Clock::now();
                    g_hold.on = true;
                    RE::BSInputDeviceManager::GetSingleton()->AddEventSink(&g_hold);
                }
                return sent;
            });
            if (r.contains("error")) {
                if (n) r["error"] = r["error"].get<std::string>() + std::format(" (after {} of {} presses)", n, times);
                return r;
            }
            controls = r["controls"];
            down = true;
            const auto start = Clock::now();
            auto held = [&]() { return std::chrono::duration<float>(Clock::now() - start).count(); };
            while (held() * 1000.0f < static_cast<float>(hold) && g_hold.on) std::this_thread::sleep_for(8ms);
            g_hold.on = false;
            const float h = held();
            const auto up = buttons;
            auto release = [up, h]() {
                RE::BSInputDeviceManager::GetSingleton()->RemoveEventSink(&g_hold);
                return Send(up, 0.0f, h);
            };
            try { down = OnGame(release).contains("error"); } catch (...) {}
            if (down) TaskQueue::Post([release]() { release(); });   // the game was busy: it gets the release when it is back
            if (n + 1 < times) std::this_thread::sleep_for(60ms);
        }
        std::this_thread::sleep_for(150ms);
        json out = {{"pressed", key.empty() ? control : key}, {"times", times}, {"meant", controls}};
        try { out["openMenus"] = OnGame([]() -> json { return {{"m", OpenMenus()}}; })["m"]; } catch (...) { out["note"] = "the game is busy now (loading?)"; }
        if (std::all_of(controls.begin(), controls.end(), [](const json& c) { return c == ""; })) out["note"] = "not bound to a control here; an open menu still gets the key itself";
        return out;
    }

    json ReadMenu(const json& params) {
        const auto menu = params.value("menu", std::string()), match = Lower(params.value("match", std::string()));
        const int limit = std::clamp(params.value("limit", 60), 1, 1000);
        const bool detail = params.value("detail", false), texts = params.value("texts", false);
        if (auto why = Helpers::NeedsAE(); !why.empty()) return {{"error", why}};
        json r = OnGame([=]() { return ReadAll(menu, match, limit, detail, texts); });
        return r.contains("error") ? Fail(r) : r;
    }

    json SelectItem(const json& params) {
        const auto menu = params.value("menu", std::string()), list = params.value("list", std::string()), text = params.value("text", std::string());
        const int index = params.value("index", -1);
        const bool press = params.value("press", true);
        if (text.empty() == (index < 0)) return {{"error", "Give text or index"}};
        if (auto why = Helpers::NeedsAE(); !why.empty()) return {{"error", why}};
        const json guard = press ? GuardMcm() : json::object();
        if (guard.contains("error")) return guard;
        json r = OnGame([=]() -> json {
            if (auto why = NotNow(); !why.empty()) return {{"error", why}};
            struct Hit { std::string menu; RE::GPtr<RE::GFxMovieView> movie; List list; int index; std::string text; };
            std::vector<Hit> hits;
            json lists = json::array(), last;
            bool covered = false;
            for (const auto& name : menu.empty() ? OpenMenus() : std::vector<std::string>{ menu }) {
                auto movie = Movie(name);
                if (!movie) continue;
                auto seen = Look(*movie);
                if (menu.empty() && covered) { for (auto& l : seen.lists) lists.push_back(name + " " + l.path); continue; }   // below another menu's list: only by name
                covered |= !seen.lists.empty();
                for (auto& l : seen.lists) {
                    lists.push_back(name + " " + l.path);
                    if (!list.empty() && !Lower(l.path).ends_with(Lower(list))) continue;
                    const Value entries = Member(l.object, "entryList");
                    std::vector<std::pair<int, std::string>> rows;
                    for (std::uint32_t i = 0; i < Count(entries, 5000); ++i) {
                        Value e;
                        if (entries.GetElement(i, &e) && Shown(l.object, static_cast<int>(i))) rows.emplace_back(static_cast<int>(i), EntryText(e));
                    }
                    json at = index;
                    if (!text.empty()) at = PickByText(rows, text);
                    if (at.is_object()) { if (at.contains("matches") || last.is_null()) last = at; continue; }
                    auto row = std::find_if(rows.begin(), rows.end(), [&](auto& x) { return x.first == at.get<int>(); });
                    if (row == rows.end()) { last = {{"error", std::format("Entry {} is not in this list, or its filter hides it", index)}}; continue; }
                    hits.push_back({ name, movie, l, row->first, row->second });
                }
            }
            if (hits.empty() && last.is_null() && !list.empty()) return {{"error", "No open list's path ends with " + list}, {"lists", lists}};
            if (hits.empty()) {
                json e = last.is_null() ? json{{"error", "No list to choose from"}} : last;
                e["lists"] = lists;
                return e;
            }
            // one list fits, but another holds several that do: that is not clear either
            if (last.is_object() && last.contains("matches")) { last["lists"] = lists; return last; }
            if (hits.size() > 1) {
                json which = json::array();
                for (auto& h : hits) which.push_back({{"menu", h.menu}, {"list", h.list.path}, {"i", h.index}, {"text", h.text}});
                return {{"error", "More than one list has it: give list"}, {"matches", which}};
            }
            auto& h = hits[0];
            if (h.menu == RE::DialogueMenu::MENU_NAME) return {{"error", "Use dialogue (action=say) for the dialogue menu"}};
            if (press && h.menu == RE::JournalMenu::MENU_NAME && !McmOpen()) {
                if (!text.empty() && Lower(text) != Lower(h.text)) return {{"error", "In the journal give the whole text: \"" + h.text + "\""}};
                for (const char* k : { "$QUICKSAVE", "$SAVE", "$LOAD", "$QUIT" }) {
                    std::string s;
                    if (!SKSE::Translation::Translate(k, s) || s.empty()) s = k + 1;
                    if (Lower(s) == Lower(h.text) || Lower(k + 1) == Lower(h.text))
                        return {{"error", "\"" + h.text + "\" is not pressed from here: use save_game, load_save or quit_game, which check that it is safe"}};
                }
            }
            {
                const Value entries = Member(h.list.object, "entryList");
                Value e;
                if (press && static_cast<std::uint32_t>(h.index) < Count(entries, 5000) && entries.GetElement(h.index, &e) && Off(e)) return {{"error", "This entry is switched off: " + h.text}};
            }
            const Value args[2]{ Value(static_cast<double>(h.index)), Value(0.0) };
            Do(h.list.object, "doSetSelectedIndex", args, 2);
            const Value now = Member(h.list.object, "selectedIndex");
            if (!now.IsNumber() || static_cast<int>(now.GetNumber()) != h.index) return {{"error", "The list did not take the selection (it may be switched off while something else has the focus)"}};
            json out = {{"menu", h.menu}, {"list", h.list.path}, {"index", h.index}, {"text", h.text}, {"pressed", false}};
            if (press) {
                for (const char* off : { "disableInput", "disableSelection" })
                    if (const Value v = Member(h.list.object, off); v.IsBool() && v.GetBool()) return {{"error", "The entry is selected, but the list takes no input right now"}};
                if (BoxOpen()) return {{"error", kBox}};   // selecting it opened one
                out["pressed"] = Do(h.list.object, "onItemPress");
            }
            return out;
        });
        if (r.contains("error")) return Fail(r);
        std::this_thread::sleep_for(300ms);
        try {
            json after = OnGame([]() -> json { return {{"openMenus", OpenMenus()}, {"box", BoxOpen()}}; });
            r["openMenus"] = after["openMenus"];
            if (after["box"] == true) r["messageBox"] = kBox;
            if (guard.contains("madeBackup")) r["mcmBackup"] = "MCM settings files were copied first; put them back with mcm_settings action=restore";
        } catch (...) { r["note"] = "the game is busy now (loading?)"; }
        return r;
    }

    json Dialogue(const json& params) {
        const auto action = params.value("action", std::string("read"));
        const auto text = params.value("text", std::string()), refId = params.value("refId", std::string());
        const int index = params.value("index", -1);
        const bool skip = params.value("skip", true);
        const double wait = std::clamp(params.value("waitSeconds", 15.0), 0.5, 60.0);
        auto finish = [](json now, const json& lines) {
            if (!lines.empty()) now["said"] = lines;
            return now;
        };
        json lines = json::array();
        if (auto why = Helpers::NeedsAE(); !why.empty()) return {{"error", why}};

        if (action == "read") return OnGame([]() { return ReadTalk().all; });

        if (action == "start") {
            if (refId.empty()) return {{"error", "start needs refId: who to talk to"}};
            json r = OnGame([refId]() -> json {
                if (auto why = NotNow(); !why.empty()) return {{"error", why}};
                auto* ui = RE::UI::GetSingleton();
                if (ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME)) return {{"error", "A conversation is already open: close it first"}};
                if (ui->GameIsPaused()) return {{"error", "The game is paused by a menu: close it first"}, {"openMenus", OpenMenus()}};
                RE::TESForm* form = nullptr;
                try { form = RE::TESForm::LookupByID(Helpers::ParseFormId(refId)); } catch (...) {}
                auto* who = form ? form->As<RE::Actor>() : nullptr;
                auto* player = RE::PlayerCharacter::GetSingleton();
                if (!who || !player) return {{"error", "Not an actor in the world: " + refId}};
                if (!who->Get3D() || who->IsDisabled()) return {{"error", "This actor is not loaded here"}};
                if (who->IsDead()) return {{"error", "This actor is dead"}};
                if (player->IsInCombat()) return {{"error", "The player is in combat"}};
                const float away = who->GetPosition().GetDistance(player->GetPosition());
                if (away > 600.0f) return {{"error", std::format("Too far away ({:.0f} units; at most 600): use move_to_npc first", away)}};
                const auto id = Id(who);
                return {{"took", who->ActivateRef(player, 0, nullptr, 0, false)}, {"who", id}};
            });
            if (r.contains("error")) return Fail(r);
            const auto end = Clock::now() + 4s;
            bool open = false;
            while (!open && Clock::now() < end) {
                std::this_thread::sleep_for(100ms);
                open = OnGame([]() -> json { return {{"o", Movie(RE::DialogueMenu::MENU_NAME) != nullptr}}; })["o"].get<bool>();
            }
            if (!open) return {{"open", false}, {"activated", r["took"]}, {"note", "No conversation opened: they may only have a remark to say, be busy, in a scene, or asleep"}};
            const json with = OnGame([]() { return ReadTalk().all; });
            if (with.contains("speaker") && with["speaker"]["refId"] != r["who"])
                return {{"error", "Someone else started talking: " + with["speaker"]["name"].get<std::string>() + " " + with["speaker"]["refId"].dump()}};
            return finish(Follow(lines, wait, skip), lines);
        }

        if (action == "say") {
            if (text.empty() == (index < 0)) return {{"error", "say needs text or index"}};
            json now = Follow(lines, wait, skip);   // a greeting may still be running
            if (!now.value("open", false)) return {{"error", "No conversation is open"}};
            if (now.contains("messageBox")) return {{"error", kBox}};
            if (now.contains("otherMenu")) return {{"error", "Another menu is open over the conversation: " + now["otherMenu"].get<std::string>()}};
            if (now.value("state", std::string()) != "choose") return {{"error", "They are still talking: wait, or allow skip"}};
            if (!refId.empty()) {
                RE::FormID want = 0, is = 0;
                try { want = Helpers::ParseFormId(refId); } catch (...) { return {{"error", "Not a refId: " + refId}}; }
                try { if (now.contains("speaker")) is = Helpers::ParseFormId(now["speaker"].value("refId", std::string())); } catch (...) {}
                if (is != want) return {{"error", is ? "Somebody else is talking now: " + now["speaker"].dump() : std::string("It is not known who is talking now")}};
            }
            json r = OnGame([=]() -> json {
                auto t = ReadTalk();
                if (t.box) return {{"error", kBox}};
                if (t.other) return {{"error", "Another menu opened over the conversation"}};
                // the choice belongs to the list that was read: another speaker or other topics since then are an error
                if (t.all.value("speaker", json(nullptr)) != now.value("speaker", json(nullptr))) return {{"error", "The speaker changed before the choice"}};
                auto texts = [](const json& all) { json a = json::array(); if (all.contains("topics")) for (auto& x : all["topics"]) a.push_back({ x["i"], x["text"] }); return a; };
                if (texts(t.all) != texts(now)) return {{"error", "The topics changed before the choice: read them again"}, {"topics", t.all.value("topics", json::array())}};
                if (!t.open || t.state != 1) return {{"error", "The topic list closed before the choice"}};
                std::vector<std::pair<int, std::string>> rows;
                for (auto& row : t.all["topics"]) rows.emplace_back(row["i"].get<int>(), row["text"].get<std::string>());
                json at = index;
                if (!text.empty()) at = PickByText(rows, text);
                if (at.is_object()) { at["topics"] = t.all["topics"]; return at; }
                const json* chosen = nullptr;
                for (auto& row : t.all["topics"]) if (row["i"] == at) chosen = &row;
                if (!chosen) return {{"error", std::format("There is no topic {}", index)}, {"topics", t.all["topics"]}};
                auto movie = Movie(RE::DialogueMenu::MENU_NAME);
                Value list;
                if (!movie || !movie->GetVariable(&list, "_root.DialogueMenu_mc.TopicList") || !Holds(list)) return {{"error", "The topic list is gone"}};
                const Value args[2]{ Value(static_cast<double>(at.get<int>())), Value(0.0) };
                Do(list, "doSetSelectedIndex", args, 2);
                const Value got = Member(list, "selectedIndex");
                if (!got.IsNumber() || static_cast<int>(got.GetNumber()) != at.get<int>()) return {{"error", "The topic list did not take the choice"}};
                // the menu waits 0.75 s after a voice line before it takes a choice; with the list up that wait has no use
                if (!Progress(true)) return {{"error", "The dialogue menu did not take the choice"}};
                return {{"chose", *chosen}};
            });
            if (r.contains("error")) return Fail(r);
            json said = lines;   // what was still being said before the choice belongs to the answer too
            std::this_thread::sleep_for(150ms);
            json after = finish(Follow(said, wait, skip), said);
            after["chose"] = r["chose"];
            return after;
        }

        if (action == "skip") {
            json r = OnGame([]() -> json { return {{"open", Movie(RE::DialogueMenu::MENU_NAME) != nullptr}}; });
            if (r["open"] != true) return {{"error", "No conversation is open"}};
            return finish(Follow(lines, wait, true), lines);
        }

        if (action == "close") {
            json r = OnGame([]() -> json {
                if (BoxOpen()) return {{"error", kBox}};
                auto movie = Movie(RE::DialogueMenu::MENU_NAME);
                if (!movie) return {{"wasOpen", false}};
                for (auto& m : OpenMenus()) if (m != RE::DialogueMenu::MENU_NAME) return {{"error", "Close " + m + " first (press_key tab)"}};
                Value menu;
                movie->GetVariable(&menu, "_root.DialogueMenu_mc");
                if (!Holds(menu)) return {{"error", "This list's dialogue menu is not one Conduit knows: close it with press_key tab"}};
                return {{"wasOpen", true}, {"asked", Do(menu, "StartHideMenu")}};
            });
            if (r.contains("error") || r["wasOpen"] != true) return r;
            for (int i = 0; i < 30; ++i) {
                std::this_thread::sleep_for(100ms);
                if (OnGame([]() -> json { return {{"o", Movie(RE::DialogueMenu::MENU_NAME) != nullptr}}; })["o"] == false) { r["closed"] = true; return r; }
            }
            r["closed"] = false;
            return r;
        }
        return {{"error", "action must be read, start, say, skip or close"}};
    }
}
