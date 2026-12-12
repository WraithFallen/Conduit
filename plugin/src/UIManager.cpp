#include "UIManager.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <format>
#include <functional>
#include <string>

namespace Conduit::UIManager {

    using json = nlohmann::json;

    // from SkyLink upstream v1.7.0 UIManager (MIT, jarvann/SkryimMCM; their FEAT-302). Upstream
    // builds against CommonLibVR-ng, whose MessageBoxMenu has GetCurrentMessageBoxData / SelectOption; our CommonLibSSE-NG
    // pin does not, so the three engine touches are reproduced here from CommonLibVR-ng 47fdd27 (same Address Library ids).
    // Our MessageBoxData names the fields unk3C (cancelButtonIndex) and unk4C (buttonPressOffset).
    namespace {
        RE::BSTArray<RE::MessageBoxData*>* Queue() {
            static REL::Relocation<RE::BSTArray<RE::MessageBoxData*>*> queue{ RELOCATION_ID(519819, 406362) };
            return queue.get();
        }

        // The queue is LIFO: the box on screen is the last one queued.
        RE::MessageBoxData* Current() {
            auto* q = Queue();
            return (!q || q->empty()) ? nullptr : q->back();
        }

        void RemoveFromQueue(RE::MessageBoxData* data) {
            // Engine ABI (menu, data): the menu pointer is ignored because the queue is global. Destroys data.
            using func_t = void (*)(RE::MessageBoxMenu*, RE::MessageBoxData*);
            static REL::Relocation<func_t> func{ RELOCATION_ID(51426, 52284) };
            func(nullptr, data);
        }

        // As if button `index` was clicked: pop the message, hide the menu when nothing else is queued, then run the
        // box's callback with buttonPressOffset + index. The callback is held first, because removal destroys data.
        void SelectOption(RE::MessageBoxData* data, std::int32_t index) {
            RE::BSTSmartPointer<RE::IMessageBoxCallback> callback = data->callback;
            const auto option = static_cast<std::uint8_t>(data->unk4C + index);
            RemoveFromQueue(data);
            if (!Current()) {
                if (auto* uiQueue = RE::UIMessageQueue::GetSingleton()) {
                    uiQueue->AddMessage(RE::MessageBoxMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide, nullptr);
                }
            }
            if (callback) callback->Run(static_cast<RE::IMessageBoxCallback::Message>(option));
        }

        std::string Text(const RE::BSString& s) { return Helpers::Utf8(s.c_str()); }

        // Another box, or the same text queued again, gets another ID, so an answer never lands on a box that was not read.
        // the ID was a 32-bit hash of the body plus the low 28 bits of the address, so a replacement box with the
        // same text at a reused address took the old ID. It now covers the body, every label, the callback object and the
        // full address, as a 64-bit hash. An identical box at the same address with the same callback stays
        // indistinguishable; nothing short of an engine hook could tell those apart.
        std::string BoxId(const RE::MessageBoxData* data, const std::string& text) {
            std::string key = text;
            for (const auto& b : data->buttonText) { key += '\x1F'; key += Text(b); }
            const auto h = static_cast<std::uint64_t>(std::hash<std::string>{}(key));
            return std::format("{:016X}-{:X}-{:X}", h, reinterpret_cast<std::uintptr_t>(data),
                               reinterpret_cast<std::uintptr_t>(data->callback.get()));
        }
    }

    json GetMessageBox() {
        auto* ui = RE::UI::GetSingleton();
        if (!ui || !ui->IsMenuOpen(RE::MessageBoxMenu::MENU_NAME)) return {{"open", false}};
        auto* data = Current();
        if (!data) return {{"open", true}, {"readable", false}, {"note", "A message box is open but its text can't be read (a mod may draw its own)"}};
        json buttons = json::array();
        for (const auto& b : data->buttonText) buttons.push_back(Text(b));
        const auto text = Text(data->bodyText);
        json out = {{"open", true}, {"readable", true}, {"boxId", BoxId(data, text)}, {"text", text}, {"buttons", buttons},
                    {"cancelButton", data->unk3C}, {"waiting", Queue() ? Queue()->size() : 0u}};
        if (buttons.empty()) out["note"] = "This box has no buttons to press, so AnswerMessageBox cannot close it";
        // the answer goes to the queued box even when another menu covers it; say so when that is the case.
        if (ui->GameIsPaused() && !ui->IsMenuOpen(RE::Console::MENU_NAME)) {
            for (const auto& item : ui->menuMap) {
                const auto& name = item.first;
                const auto& menu = item.second.menu;
                if (name != RE::MessageBoxMenu::MENU_NAME && menu && ui->IsMenuOpen(name) && menu->depthPriority > 10) {
                    out["coveredBy"] = std::string(name.c_str());
                    break;
                }
            }
        }
        return out;
    }

    json AnswerMessageBox(const std::string& boxId, int button) {
        auto* ui = RE::UI::GetSingleton();
        auto* data = ui && ui->IsMenuOpen(RE::MessageBoxMenu::MENU_NAME) ? Current() : nullptr;
        if (!data) return {{"error", "No message box is open"}};
        const auto text = Text(data->bodyText);
        if (BoxId(data, text) != boxId) return {{"error", "The box on screen isn't the one that was read: read it again before answering"}, {"now", text}};
        const int count = static_cast<int>(data->buttonText.size());
        if (button < 0 || button >= count) return {{"error", std::format("Button {} doesn't exist (0 to {})", button, count - 1)}};
        const auto label = Text(data->buttonText[button]);
        SelectOption(data, button);
        return {{"answered", label}, {"button", button}, {"text", text}};
    }

    json GetMenuState() {
        auto* ui = RE::UI::GetSingleton();
        if (!ui) return {{"error", "UI not available"}};

        json result;
        result["gameIsPaused"] = ui->GameIsPaused();

        // Check common menus
        static const char* menus[] = {
            "Console", "InventoryMenu", "MagicMenu", "MapMenu",
            "StatsMenu", "ContainerMenu", "Dialogue Menu", "BarterMenu",          // was "DialogueMenu" / "LockpickingMenu",
            "FavoritesMenu", "Journal Menu", "Book Menu", "Lockpicking Menu",     // names the UI never registers
            "Loading Menu", "MessageBoxMenu", "TweenMenu", "Sleep/Wait Menu",
            "Crafting Menu", "Training Menu", "RaceSex Menu", "GiftMenu", "LevelUp Menu", "Tutorial Menu"
        };

        json openMenus = json::array();
        for (auto* menu : menus) {
            if (ui->IsMenuOpen(menu)) {
                openMenus.push_back(menu);
            }
        }
        // SkyLink upstream BUG-081 (MIT): a mod's own menu (CustomMenu: MCM Recorder, custom skill pickers...) that takes the
        // cursor counts as open too; the summary said none were open while one had the cursor.
        for (const auto& item : ui->menuMap) {
            const auto& menu = item.second.menu;
            // our CommonLib pin's UsesCursor tests bit 3 (kUsesMenuContext), not kUsesCursor (bit 2); test the
            // flag itself.
            if (!menu || !menu->OnStack() || menu->AlwaysOpen() || !menu->menuFlags.all(RE::UI_MENU_FLAGS::kUsesCursor)) continue;
            const std::string n = item.first.c_str();
            if (n == "Cursor Menu" || n == "HUD Menu" || n == "Fader Menu") continue;
            if (std::find(openMenus.begin(), openMenus.end(), json(n)) == openMenus.end()) openMenus.push_back(n);
        }
        result["openMenus"] = openMenus;
        result["menuCount"] = openMenus.size();

        return result;
    }

}
