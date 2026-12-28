#include "InventoryManager.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <format>
#include <unordered_set>

namespace Conduit::InventoryManager {

    using json = nlohmann::json;

    json AddItem(const std::string& formIdHex, int count) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(formIdHex));
            if (!form) return {{"error", "Form not found: " + formIdHex}};

            auto* boundObj = form->As<RE::TESBoundObject>();
            if (!boundObj) return {{"error", "Not a valid item: " + formIdHex}};

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return {{"error", "Player not available"}};

            player->AddObjectToContainer(boundObj, nullptr, count, nullptr);
            return {{"added", true}, {"formId", formIdHex}, {"count", count}, {"name", form->GetName()}};
        } catch (...) {
            return {{"error", "Invalid FormID: " + formIdHex}};
        }
    }

    json RemoveItem(const std::string& formIdHex, int count) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(formIdHex));
            if (!form) return {{"error", "Form not found: " + formIdHex}};

            auto* boundObj = form->As<RE::TESBoundObject>();
            if (!boundObj) return {{"error", "Not a valid item: " + formIdHex}};

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return {{"error", "Player not available"}};

            player->RemoveItem(boundObj, count, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
            return {{"removed", true}, {"formId", formIdHex}, {"count", count}, {"name", form->GetName()}};
        } catch (...) {
            return {{"error", "Invalid FormID: " + formIdHex}};
        }
    }

    json EquipItem(const std::string& formIdHex) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(formIdHex));
            if (!form) return {{"error", "Form not found: " + formIdHex}};

            auto* boundObj = form->As<RE::TESBoundObject>();
            if (!boundObj) return {{"error", "Not an equippable item: " + formIdHex}};

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return {{"error", "Player not available"}};

            auto* equipManager = RE::ActorEquipManager::GetSingleton();
            if (!equipManager) return {{"error", "Equip manager not available"}};

            equipManager->EquipObject(player, boundObj);
            return {{"equipped", true}, {"formId", formIdHex}, {"name", form->GetName()}};
        } catch (...) {
            return {{"error", "Invalid FormID: " + formIdHex}};
        }
    }

    json UnequipItem(const std::string& formIdHex) {
        try {
            auto* form = RE::TESForm::LookupByID(Helpers::ParseFormId(formIdHex));
            if (!form) return {{"error", "Form not found: " + formIdHex}};

            auto* boundObj = form->As<RE::TESBoundObject>();
            if (!boundObj) return {{"error", "Not an equippable item: " + formIdHex}};

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) return {{"error", "Player not available"}};

            auto* equipManager = RE::ActorEquipManager::GetSingleton();
            if (!equipManager) return {{"error", "Equip manager not available"}};

            equipManager->UnequipObject(player, boundObj);
            return {{"unequipped", true}, {"formId", formIdHex}, {"name", form->GetName()}};
        } catch (...) {
            return {{"error", "Invalid FormID: " + formIdHex}};
        }
    }

    // from SkyLink upstream v1.7.0 InventoryManager (MIT, jarvann/SkryimMCM; their FEAT-205).
    namespace {
        // Vanilla equip slots (Skyrim.esm), by form ID rather than BGSDefaultObjectManager (its table moved in 1.7.99).
        constexpr RE::FormID kRightHandSlot = 0x00013F42;
        constexpr RE::FormID kLeftHandSlot = 0x00013F43;

        const RE::BGSEquipSlot* HandSlot(const std::string& hand) {
            if (hand == "left") return RE::TESForm::LookupByID<RE::BGSEquipSlot>(kLeftHandSlot);
            if (hand == "right") return RE::TESForm::LookupByID<RE::BGSEquipSlot>(kRightHandSlot);
            return nullptr;
        }

        std::string DisplayName(RE::TESForm* form) {
            const char* name = form->GetName();
            return (name && name[0]) ? name : std::format("{:08X}", form->GetFormID());
        }

        // False when the armor has no model for this actor's race and sex (it is worn but nothing shows).
        bool ArmorShowsOn(RE::TESObjectARMO* armor, RE::Actor* actor) {
            auto* npc = actor ? actor->GetActorBase() : nullptr;
            auto* race = actor ? actor->GetRace() : nullptr;
            if (!armor || !npc || !race || armor->armorAddons.empty()) return true;
            const auto sex = npc->GetSex() == RE::SEX::kFemale ? RE::SEXES::kFemale : RE::SEXES::kMale;
            for (auto* addon : armor->armorAddons) {
                if (!addon) continue;
                const bool fits = addon->IsValidRace(race) || (race->armorParentRace && addon->IsValidRace(race->armorParentRace));
                const char* model = addon->bipedModels[sex].GetModel();
                const char* other = addon->bipedModels[1 - sex].GetModel();
                if (fits && ((model && *model) || (other && *other))) return true;
            }
            return false;
        }

        // The inventory entry's extra data carries enchantments, tempering and custom names, so equip the copy the actor
        // has rather than a plain base item. When unequipping, prefer the copy that is worn.
        // a requested hand now picks the copy worn in THAT hand (kWornLeft = left, kWorn = right), so a left-hand
        // unequip no longer sends the right-hand copy's data with the left slot; and an unequip with no worn copy passes no
        // extra list instead of the first unworn one.
        RE::ExtraDataList* PickExtraList(RE::InventoryEntryData* entry, bool wantWorn, const std::string& hand) {
            if (!entry || !entry->extraLists) return nullptr;
            RE::ExtraDataList* anyWorn = nullptr;
            for (auto* xList : *entry->extraLists) {
                if (!xList) continue;
                const bool right = xList->HasType(RE::ExtraDataType::kWorn);
                const bool left = xList->HasType(RE::ExtraDataType::kWornLeft);
                if (!wantWorn) {
                    if (!right && !left) return xList;
                    continue;
                }
                if ((hand == "left" && left) || (hand == "right" && right)) return xList;
                if ((right || left) && !anyWorn) anyWorn = xList;
            }
            return (wantWorn && hand != "left" && hand != "right") ? anyWorn : nullptr;
        }

        // /722: what the actor wears right now. A weapon or light with an explicit hand is checked in THAT hand
        // (either hand let a refused right-hand equip pass when the form sat in the left).
        std::optional<bool> WornState(RE::Actor* actor, RE::TESForm* form, const std::string& hand) {
            if (auto* armo = form->As<RE::TESObjectARMO>())
                return actor->GetWornArmor(armo->GetFormID()) != nullptr;
            if (form->Is(RE::FormType::Weapon) || form->Is(RE::FormType::Light)) {
                if (hand == "left") return actor->GetEquippedObject(true) == form;
                if (hand == "right") return actor->GetEquippedObject(false) == form;
                return actor->GetEquippedObject(true) == form || actor->GetEquippedObject(false) == form;
            }
            if (auto* ammo = form->As<RE::TESAmmo>()) return actor->GetCurrentAmmo() == ammo;
            return std::nullopt;   // other equippables: no reliable read-back
        }

        json EquipOne(RE::Actor* actor, RE::ActorEquipManager* equipManager,
                      RE::TESObjectREFR::InventoryItemMap& inventory, const json& item, bool unequip) {
            json r;
            if (!item.is_string() && !item.is_object()) return json{{"ok", false}, {"error", "Each item is a form ID string or {formId, hand}"}};
            const std::string formIdHex = item.is_string() ? item.get<std::string>() : item.value("formId", "");
            const std::string hand = item.is_object() ? item.value("hand", "") : "";
            r["formId"] = formIdHex;
            if (!hand.empty()) r["hand"] = hand;

            auto fail = [&](const std::string& message) {
                r["ok"] = false;
                r["error"] = message;
                return r;
            };

            if (formIdHex.empty()) return fail("Missing formId");
            if (!hand.empty() && hand != "left" && hand != "right" && hand != "both")
                return fail("hand must be left, right or both");

            RE::TESForm* form = nullptr;
            try {
                form = RE::TESForm::LookupByID(Helpers::ParseFormId(formIdHex));
            } catch (...) {
                return fail("Invalid form ID");
            }
            if (!form) return fail("Form not found");
            r["name"] = DisplayName(form);

            if (auto* spell = form->As<RE::SpellItem>()) {
                if (unequip) return fail("Unequipping a spell is not supported: equip another spell or a weapon in that hand instead");
                if (hand == "both") {
                    equipManager->EquipSpell(actor, spell, HandSlot("left"));
                    equipManager->EquipSpell(actor, spell, HandSlot("right"));
                } else {
                    equipManager->EquipSpell(actor, spell, HandSlot(hand.empty() ? "right" : hand));
                }
                r["type"] = "spell";
                r["ok"] = true;
                r["verified"] = false;   // no read-back for spells yet
                return r;
            }

            if (auto* shout = form->As<RE::TESShout>()) {
                if (unequip) return fail("Unequipping a shout is not supported: equip another shout or power instead");
                equipManager->EquipShout(actor, shout);
                r["type"] = "shout";
                r["ok"] = true;
                // The voice slot is set at once when the actor can use it.
                r["verified"] = actor->GetActorRuntimeData().selectedPower == shout;
                return r;
            }

            auto* object = form->As<RE::TESBoundObject>();
            if (!object) return fail("Not an item, spell or shout");

            auto it = inventory.find(object);
            const auto count = it != inventory.end() ? it->second.first : 0;
            if (count <= 0) return fail("Not in the inventory: add it first (add_item)");

            const RE::BGSEquipSlot* slot = nullptr;
            if (form->Is(RE::FormType::Weapon) && hand == "both") return fail("hand 'both' applies to spells; a weapon goes in one hand");
            if (form->Is(RE::FormType::Weapon) && (hand == "left" || hand == "right")) slot = HandSlot(hand);

            auto* extra = PickExtraList(it->second.second.get(), unequip, hand);
            // Arrows and bolts equip as a stack.
            const std::uint32_t equipCount = form->Is(RE::FormType::Ammo) ? static_cast<std::uint32_t>(count) : 1u;

            // UnequipObject's bool is only written when the change is NOT queued, so it was meaningless with
            // the queued default, and an equip was never checked. Apply now (queueEquip=false, as the inventory menu
            // does) and report what the actor actually wears afterwards.
            if (unequip) {
                equipManager->UnequipObject(actor, object, extra, equipCount, slot, false /*queue*/);
            } else {
                equipManager->EquipObject(actor, object, extra, equipCount, slot, false /*queue*/);
            }
            const auto worn = WornState(actor, form, form->Is(RE::FormType::Weapon) ? hand : "");
            if (worn && *worn == unequip) {
                return fail(unequip ? "Still worn after the unequip: the game kept it (a script or another mod may re-equip it)"
                                    : "Not worn after the equip: the game did not put it on (a requirement, a conflicting "
                                      "slot, or a mod refusing it)");
            }
            if (!worn) r["verified"] = false;
            if (!unequip && !ArmorShowsOn(form->As<RE::TESObjectARMO>(), actor)) {
                r["showsOnRace"] = false;
                r["warning"] = "Worn, but it has no model for this character's race and sex, so nothing shows (made for another race).";
            }
            r["ok"] = true;
            return r;
        }
    }

    // Each entry is a form ID string or {"formId", "hand": left|right|both}. The game applies equips on its next update,
    // so read the result back with get_equipped_items rather than trusting "ok" alone.
    json EquipItems(const json& items, const std::string& refId, bool unequip) {
        if (!items.is_array() || items.empty()) return {{"error", "items must be a non-empty list"}};

        RE::Actor* actor = nullptr;
        try {
            actor = Helpers::ResolveActor(refId);
        } catch (...) {
            return {{"error", "Invalid refId: " + refId}};
        }
        if (!actor) return {{"error", "Actor not found: " + refId}};

        auto* equipManager = RE::ActorEquipManager::GetSingleton();
        if (!equipManager) return {{"error", "Equip manager not available"}};

        // One inventory pass for the whole list, limited to the requested items.
        std::unordered_set<RE::FormID> wanted;
        for (const auto& item : items) {
            try {
                const std::string id = item.is_string() ? item.get<std::string>()
                                     : item.is_object() ? item.value("formId", "") : "";
                if (!id.empty()) wanted.insert(Helpers::ParseFormId(id));
            } catch (...) {}
        }
        // noInit, so reading an actor's inventory never creates its container changes as a side effect.
        auto inventory = actor->GetInventory([&](RE::TESBoundObject& obj) { return wanted.contains(obj.GetFormID()); }, true);

        json results = json::array();
        int succeeded = 0;
        for (const auto& item : items) {
            auto r = EquipOne(actor, equipManager, inventory, item, unequip);
            if (r.value("ok", false)) ++succeeded;
            results.push_back(std::move(r));
        }

        // each result is read back at its own step, so a later item in the batch (a second sword in the
        // same hand, a two-hander after a shield) can undo an earlier one. Re-read every verified success at the end.
        int undone = 0;
        if (results.size() > 1) {
            for (auto& r : results) {
                if (!r.value("ok", false) || r.contains("verified")) continue;
                RE::TESForm* form = nullptr;
                try { form = RE::TESForm::LookupByID(Helpers::ParseFormId(r.value("formId", ""))); } catch (...) {}
                if (!form) continue;
                const auto worn = WornState(actor, form, form->Is(RE::FormType::Weapon) ? r.value("hand", "") : "");
                if (worn && *worn == unequip) {
                    r["finalState"] = unequip ? "worn again" : "no longer worn";
                    r["note"] = "Applied, but a later item in this batch reversed it.";
                    ++undone;
                }
            }
        }

        return {
            {"undoneByLaterItem", undone},
            {"actor", actor->IsPlayerRef() ? "player" : std::format("{:08X}", actor->GetFormID())},
            {"action", unequip ? "unequip" : "equip"},
            {"succeeded", succeeded},
            {"failed", static_cast<int>(results.size()) - succeeded},
            {"results", results}
        };
    }

}
