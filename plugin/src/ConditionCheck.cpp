#include "ConditionCheck.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <cfloat>
#include <cmath>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <vector>

// Lines are joined as groups: a line marked OR is grouped with the one after it, and every group must hold.
// The VALUE is read out of the game's evaluator instead of being computed here: a private copy of the line is asked with other
// comparisons ("is it == 1?", "is it >= x?"), so aliases, run-on targets and package data are resolved by the game.
// The game's own records are never written.

namespace Conduit::ConditionCheck {
    using json = nlohmann::json;
    namespace {
        using Item = RE::TESConditionItem;
        using Op = RE::CONDITION_ITEM_DATA::OpCode;
        using On = RE::CONDITIONITEMOBJECT;
        using Param = RE::SCRIPT_PARAM_TYPE;

        constexpr const char* kOps[] = { "==", "!=", ">", ">=", "<", "<=", "?", "?" };
        constexpr const char* kOn[] = { "subject", "target", "reference", "combat target", "linked reference", "quest alias", "package data", "event data", "command target" };

        // BGSEntryPoint::ENTRY_POINTS, in order
        constexpr const char* kEntryPoints[] = {
            "CalculateWeaponDamage", "CalculateMyCriticalHitChance", "CalculateMyCriticalHitDamage", "CalculateMineExplodeChance", "AdjustLimbDamage", "AdjustBookSkillPoints",
            "ModRecoveredHealth", "GetShouldAttack", "ModBuyPrices", "AddLeveledListOnDeath", "GetMaxCarryWeight", "ModAddictionChance", "ModAddictionDuration",
            "ModPositiveChemDuration", "Activate", "IgnoreRunningDuringDetection", "IgnoreBrokenLock", "ModEnemyCriticalHitChance", "ModSneakAttackMult", "ModMaxPlaceableMines",
            "ModBowZoom", "ModRecoverArrowChance", "ModSkillUse", "ModTelekinesisDistance", "ModTelekinesisDamageMult", "ModTelekinesisDamage", "ModBashingDamage",
            "ModPowerAttackStamina", "ModPowerAttackDamage", "ModSpellMagnitude", "ModSpellDuration", "ModSecondaryValueWeight", "ModArmorWeight", "ModIncomingStagger",
            "ModTargetStagger", "ModAttackDamage", "ModIncomingDamage", "ModTargetDamageResistance", "ModSpellCost", "ModPercentBlocked", "ModShieldDeflectArrowChance",
            "ModIncomingSpellMagnitude", "ModIncomingSpellDuration", "ModPlayerIntimidation", "ModPlayerReputation", "ModFavorPoints", "ModBribeAmount", "ModDetectionLight",
            "ModDetectionMovement", "ModSoulGemRecharge", "SetSweepAttack", "ApplyCombatHitSpell", "ApplyBashingSpell", "ApplyReanimateSpell", "SetBooleanGraphVariable",
            "ModSpellCastingSoundEvent", "ModPickpocketChance", "ModDetectionSneakSkill", "ModFallingDamage", "ModLockpickSweetSpot", "ModSellPrices", "CanPickpocketEquippedItem",
            "ModLockpickLevelAllowed", "SetLockpickStartingArc", "SetProgressionPicking", "MakeLockpicksUnbreakable", "ModAlchemyEffectiveness", "ApplyWeaponSwingSpell",
            "ModCommandedActorLimit", "ApplySneakingSpell", "ModPlayerMagicSlowdown", "ModWardMagickaAbsorptionPct", "ModInitialIngredientEffectsLearned", "PurifyAlchemyIngredients",
            "FilterActivation", "CanDualCastSpell", "ModTemperingHealth", "ModEnchantmentPower", "ModSoulPctCapturedToWeapon", "ModSoulGemEnchanting",
            "ModNumberAppliedEnchantmentsAllowed", "SetActivateLabel", "ModShoutOK", "ModPoisonDoseCount", "ShouldApplyPlacedItem", "ModArmorRating", "ModLockpickingCrimeChance",
            "ModIngredientsHarvested", "ModSpellRange_TargetLoc", "ModPotionsCreated", "ModLockpickingKeyRewardChance", "AllowMountActor" };
        static_assert(std::size(kEntryPoints) == 92);

        // who the conditions are asked about; what the game would pass for this kind of record
        struct Who {
            RE::TESObjectREFR* subject = nullptr;
            RE::TESObjectREFR* target = nullptr;
            RE::TESQuest* quest = nullptr;
            RE::BGSPackageDataList* package = nullptr;
        };

        // a bitwise copy of one line, unlinked and never destroyed, so no count on what it points to changes
        struct Copy {
            alignas(Item) std::byte raw[sizeof(Item)];
            explicit Copy(const Item& from) {
                std::memcpy(raw, &from, sizeof(Item));
                get()->next = nullptr;
                get()->data.flags.isOR = false;
            }
            Item* get() { return reinterpret_cast<Item*>(raw); }
            bool Ask(const Who& who) {
                RE::ConditionCheckParams p(who.subject, who.target);
                p.quest = who.quest;
                p.packageDataList = who.package;
                return get()->IsTrue(p);
            }
            bool Ask(const Who& who, Op op, float against) {
                auto& d = get()->data;
                d.flags.opCode = op;
                d.flags.global = false;
                d.comparisonValue.g = nullptr;
                d.comparisonValue.f = against;
                return Ask(who);
            }
        };

        // the game's own verdict on a whole list, as a cross-check; CommonLib's call takes the two parties only
        std::optional<bool> WholeList(const RE::TESCondition& list, const Who& who) {
            if (who.quest || who.package) return std::nullopt;
            return list.IsTrue(who.subject, who.target);
        }

        // floats in order as integers, so a bisection over them ends at the exact value in 32 questions
        std::int64_t ToOrder(float f) { const auto i = std::bit_cast<std::int32_t>(f); return i >= 0 ? i : -static_cast<std::int64_t>(i & 0x7FFFFFFF); }
        float FromOrder(std::int64_t o) { return o >= 0 ? std::bit_cast<float>(static_cast<std::int32_t>(o)) : -std::bit_cast<float>(static_cast<std::int32_t>(-o)); }

        // nullopt = the function gave no answer (nobody to ask, a missing parameter); the line then fails whatever it compares
        std::optional<float> Value(const Item& item, const Who& who, float want) {
            Copy c(item);
            for (const float guess : { want, 0.0f, 1.0f, -1.0f })
                if (c.Ask(who, Op::kEqualTo, guess)) return guess;
            if (!c.Ask(who, Op::kGreaterThanOrEqualTo, -FLT_MAX)) return std::nullopt;
            std::int64_t lo = ToOrder(-FLT_MAX), hi = ToOrder(FLT_MAX);
            while (lo < hi) {   // the largest x with value >= x
                const auto mid = lo + (hi - lo + 1) / 2;
                if (c.Ask(who, Op::kGreaterThanOrEqualTo, FromOrder(mid))) lo = mid; else hi = mid - 1;
            }
            return FromOrder(lo);
        }

        std::string Hex(std::uint32_t v) { return std::format("{:08X}", v); }

        std::string FormText(const RE::TESForm* f) {
            if (auto e = Helpers::EditorId(f); !e.empty()) return e;
            std::string n;
            if (auto* r = f->As<RE::TESObjectREFR>()) n = Helpers::Utf8(r->GetName());
            else if (const char* s = f->GetName()) n = Helpers::Utf8(s);
            return n.empty() ? Hex(f->GetFormID()) : n + " " + Hex(f->GetFormID());
        }

        std::string AliasText(const RE::TESQuest* quest, std::uint32_t id) {
            std::string s = "alias " + std::to_string(id);
            if (!quest) return s;
            RE::BSReadLockGuard lock(quest->aliasAccessLock);
            for (auto* a : quest->aliases)
                if (a && a->aliasID == id && a->aliasName.c_str() && *a->aliasName.c_str()) s += " " + Helpers::Utf8(a->aliasName.c_str());
            if (auto it = quest->refAliasMap.find(id); it != quest->refAliasMap.end()) {
                auto ref = it->second.get();
                s += ref ? " = " + FormText(ref.get()) : std::string(" (empty)");
            }
            return s;
        }

        // a pointer is only ever called a form when the game's own form table has it under its id
        const RE::TESForm* AsForm(void* raw) {
            if (reinterpret_cast<std::uintptr_t>(raw) <= 0xFFFFFFFF) return nullptr;
            auto* f = static_cast<RE::TESForm*>(raw);
            return Helpers::FormReadable(f) && RE::TESForm::LookupByID(f->GetFormID()) == f ? f : nullptr;
        }

        // printable text up to its end, or nothing
        bool ReadPlain(const char* s, char (&out)[96]) {
            __try {
                std::size_t i = 0;
                for (; i < sizeof(out) - 1 && s[i]; ++i) {
                    if (s[i] < 32 || s[i] > 126) return false;
                    out[i] = s[i];
                }
                out[i] = 0;
                return i > 0;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
        bool ReadAddress(const void* p, std::uintptr_t& out) {
            __try {
                out = *static_cast<const std::uintptr_t*>(p);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
        // a script variable's name is a string object (or bare text, depending on the loader): what it points to is tried first
        bool ReadText(const void* p, char (&out)[96]) {
            std::uintptr_t at = 0;
            if (ReadAddress(p, at) && at > 0xFFFF && ReadPlain(reinterpret_cast<const char*>(at), out)) return true;
            return ReadPlain(static_cast<const char*>(p), out);
        }

        std::string ParamText(const RE::SCRIPT_FUNCTION& fn, int i, const Item& item, const Who& who) {
            const auto& d = item.data;
            void* raw = d.functionData.params[i];
            const auto type = static_cast<std::uint32_t>(fn.params[i].paramType.underlying());
            const auto num = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(raw));
            const auto kind = static_cast<Param>(type);
            const bool person = kind == Param::kObjectRef || kind == Param::kActor || kind == Param::kMapMarker || kind == Param::kContainerRef;   // the types aliases can fill
            if (d.flags.usePackData) return "package data";
            if ((d.flags.usesAliases && person) || type == static_cast<std::uint32_t>(Param::kAlias)) return AliasText(who.quest, num);
            if (person && !raw) return i == 0 ? "the target" : "none";
            if (const auto* f = AsForm(raw)) return FormText(f);
            switch (kind) {
                case Param::kSpellItem: case Param::kMagicItem: case Param::kMagicEffect: case Param::kPerk: case Param::kKeyword: case Param::kFaction: case Param::kQuest:
                case Param::kLocation: case Param::kRace: case Param::kClass: case Param::kFormList: case Param::kGlobal: case Param::kCell: case Param::kActorBase:
                case Param::kInventoryObject: case Param::kBGSScene: case Param::kWeather: case Param::kPackage: case Param::kVoiceType: case Param::kShout:
                case Param::kWordOfPower: case Param::kIdleForm: case Param::kEncounterZone: case Param::kMessage: case Param::kRefType: case Param::kEquipType:
                case Param::kTopic: case Param::kNPC: case Param::kObjectOrFormList: case Param::kInvObjectOrFormList: case Param::kFurnitureOrFormList: case Param::kForm: if (!raw) return "none"; break;
                case Param::kFloat: return std::format("{}", std::bit_cast<float>(num));
                case Param::kSex: return num == 1 ? "Female" : "Male";
                case Param::kActorValue:
                    if (num >= 0 && num < static_cast<int>(RE::ActorValue::kTotal))
                        if (auto* av = RE::ActorValueList::GetSingleton()->GetActorValue(static_cast<RE::ActorValue>(num)); av && av->enumName) return av->enumName;
                    break;
                case Param::kAxis: if (num >= 'X' && num <= 'Z') return std::string(1, static_cast<char>(num)); break;
                case Param::kChar: case Param::kScriptVar: case Param::kVMScriptVar: {
                    char text[96];
                    if (raw && reinterpret_cast<std::uintptr_t>(raw) > 0xFFFF && ReadText(raw, text)) return "\"" + Helpers::Utf8(text) + "\"";
                    break;
                }
                case Param::kInt: case Param::kStage: return std::to_string(num);
                default: break;
            }
            // not a form, and of a kind not known here: its bare number, or the address it holds
            if (reinterpret_cast<std::uintptr_t>(raw) > 0xFFFFFFFF) return std::format("0x{:X}", reinterpret_cast<std::uintptr_t>(raw));
            return std::to_string(num);
        }

        double Neat(float v) { return std::isfinite(v) ? std::stod(std::format("{:.7g}", v)) : static_cast<double>(v); }   // 0.00004 is not 0

        struct Line { json row; std::optional<bool> pass; bool isOr = false; };

        Line Explain(const Item& item, const Who& who) {
            Line out;
            const auto& d = item.data;
            const auto id = static_cast<std::uint16_t>(d.functionData.function.underlying());
            const bool known = id < RE::SCRIPT_FUNCTION::Commands::kScriptCommandsEnd;
            const RE::SCRIPT_FUNCTION* fn = known ? RE::SCRIPT_FUNCTION::GetFirstScriptCommand() + id : nullptr;
            out.isOr = d.flags.isOR;

            std::string text = fn && fn->functionName ? fn->functionName : std::format("function {}", id);
            if (fn && fn->numParams && fn->params) {
                std::string args;
                for (int i = 0; i < std::min<int>(fn->numParams, 2); ++i) {
                    if (fn->params[i].optional && !d.functionData.params[i]) continue;
                    if (!args.empty()) args += ", ";
                    args += ParamText(*fn, i, item, who);
                }
                if (!args.empty()) text += "(" + args + ")";
            }
            float want = d.comparisonValue.f;
            std::string wantText;
            if (d.flags.global && d.comparisonValue.g) {
                want = d.comparisonValue.g->value;
                wantText = FormText(d.comparisonValue.g) + " (" + std::format("{}", Neat(want)) + ")";
            } else {
                wantText = std::format("{}", Neat(want));
            }
            out.row["condition"] = text + " " + kOps[static_cast<int>(d.flags.opCode) & 7] + " " + wantText;

            const auto on = static_cast<std::size_t>(d.object.underlying());
            if (on != 0 || d.flags.swapTarget) {
                std::string s = on < std::size(kOn) ? kOn[on] : std::format("run on {}", on);
                switch (d.object.get()) {
                    case On::kTarget: s += who.target ? " = " + FormText(who.target) : std::string(" (nobody)"); break;
                    case On::kRef: { auto r = d.runOnRef.get(); s += r ? " = " + FormText(r.get()) : std::string(" (not loaded or gone)"); break; }
                    case On::kCombatTarget: {
                        auto* a = who.subject ? who.subject->As<RE::Actor>() : nullptr;
                        auto t = a ? a->GetActorRuntimeData().currentCombatTarget.get() : RE::NiPointer<RE::Actor>{};
                        s += t ? " = " + FormText(t.get()) : std::string(" (none)");
                        break;
                    }
                    case On::kLinkedRef: { auto* r = who.subject ? who.subject->GetLinkedRef(nullptr) : nullptr; s += r ? " = " + FormText(r) : std::string(" (none)"); break; }
                    case On::kQuestAlias: s = AliasText(who.quest, d.dataID); break;
                    default: break;
                }
                if (d.flags.swapTarget) s += ", subject and target swapped";
                out.row["runOn"] = s;
            }
            if (out.isOr) out.row["orNext"] = true;

            const std::string_view name = fn && fn->functionName ? fn->functionName : "";
            if (!fn || !fn->conditionFunction) { out.row["pass"] = false; out.row["note"] = "the game has no such condition function"; out.pass = false; return out; }
            if (name == "GetRandomPercent") { out.row["pass"] = "random"; return out; }   // a new number each time it is asked
            if ((d.flags.usePackData || d.object == On::kPackData) && !who.package) { out.row["pass"] = "unknown"; out.row["note"] = "needs the package's data"; return out; }
            if (d.object == On::kEventData || name == "GetEventData") { out.row["pass"] = "unknown"; out.row["note"] = "needs the story event that starts the quest"; return out; }
            if (d.object == On::kQuestAlias && !who.quest) { out.row["pass"] = "unknown"; out.row["note"] = "needs a quest"; return out; }

            out.pass = Copy(item).Ask(who);
            out.row["pass"] = *out.pass;
            if (const auto v = Value(item, who, want)) out.row["value"] = Neat(*v);
            else out.row["value"] = nullptr, out.row["note"] = "no answer: nobody to ask, or the function does not apply here";
            return out;
        }

        // A list the way the game reads it. ok: true / false, or nothing when a random or unknown line decides it.
        json ExplainList(const RE::TESCondition& list, const Who& who, const std::string& part, bool failedOnly, std::optional<bool>& ok) {
            json out = {{"part", part}};
            json rows = json::array(), failed = json::array();
            ok = true;
            std::size_t count = 0;
            bool skipped = false;   // a line that was not asked: asking the whole list would roll the dice, or answer without its input
            const Item* i = list.head;
            std::vector<Line> group;
            auto close = [&]() {
                bool any = false, open = false;
                for (auto& l : group) { any |= l.pass.value_or(false); open |= !l.pass.has_value(); }
                std::string text;
                for (auto& l : group) {
                    if (!text.empty()) text += " OR ";
                    text += l.row["condition"].get<std::string>();
                    if (l.row.contains("runOn")) text += " on " + l.row["runOn"].get<std::string>();
                    if (l.row.contains("value")) text += l.row["value"].is_null() ? std::string(" [no answer]") : " [is " + l.row["value"].dump() + "]";
                    if (!failedOnly) rows.push_back(std::move(l.row));
                }
                if (!any && !open) { failed.push_back(std::move(text)); ok = false; }
                else if (!any && ok.value_or(false)) ok = std::nullopt;
                group.clear();
            };
            for (; i && count < 500; i = i->next, ++count) {
                group.push_back(Explain(*i, who));
                skipped |= !group.back().pass.has_value();
                if (!group.back().isOr) close();
            }
            if (!group.empty()) close();
            if (i) {
                skipped = true;
                if (ok.value_or(false)) ok = std::nullopt;
                out["note"] = "only the first 500 lines were read";
            }
            out["passes"] = ok ? json(*ok) : json("depends");
            if (!failed.empty()) out["failing"] = std::move(failed);
            if (!count) out["passes"] = true, out["note"] = "no conditions";
            // the game's verdict on the whole list, as a check on the reading above
            if (const auto whole = count && ok && !skipped ? WholeList(list, who) : std::nullopt; whole && *whole != *ok) out["disagrees"] = "the game's own answer for the whole list is the opposite; trust the game";
            if (!failedOnly && count) out["conditions"] = std::move(rows);
            else if (count) out["lines"] = count;
            return out;
        }

        json Ref(const RE::TESForm* f) {
            if (!f) return nullptr;
            json r = {{"id", Hex(f->GetFormID())}};
            if (auto e = Helpers::EditorId(f); !e.empty()) r["editorId"] = e;
            auto* ref = f->As<RE::TESObjectREFR>();
            if (const char* n = ref ? ref->GetName() : f->GetName(); n && *n) r["name"] = Helpers::Utf8(n);
            return r;
        }

        json QuestState(const RE::TESQuest* q) {
            json r = Ref(q);
            r["running"] = Helpers::QuestRunning(q);
            r["stage"] = q->currentStage;
            return r;
        }

        RE::TESObjectREFR* FindRef(const std::string& id, std::string& problem) {
            if (id.empty() || id == "player") return RE::PlayerCharacter::GetSingleton();
            RE::TESForm* f = nullptr;
            try { f = RE::TESForm::LookupByID(Helpers::ParseFormId(id)); } catch (...) {}
            auto* r = f ? f->As<RE::TESObjectREFR>() : nullptr;
            if (!r) problem = f ? id + " is a record, not something placed in the world: give the refId" : "Reference not found: " + id;
            return r;
        }
    }

    json Check(const json& params) {
        const auto formText = params.value("formId", std::string());
        const auto actorText = params.value("actor", std::string("player"));
        const auto targetText = params.value("target", std::string());
        if (auto why = Helpers::NeedsAE(); !why.empty()) return {{"error", why}};
        const bool failedOnly = params.value("failedOnly", false);
        const int limit = std::clamp(params.value("limit", 40), 1, 300);

        RE::TESForm* form = nullptr;
        try { form = RE::TESForm::LookupByID(Helpers::ParseFormId(formText)); } catch (...) {}
        if (!form) form = RE::TESForm::LookupByEditorID(formText);
        if (form && form->IsDeleted()) return {{"error", formText + " is marked deleted by a plugin, so the game does not use it"}};
        // a quest loads its topics' lines when it starts and frees them when it stops
        if (!form || !Helpers::FormReadable(form))
            return {{"error", "No record with this FormID or EditorID: " + formText + ". A dialogue line exists only while its quest runs: ask about its topic instead"}};
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->GetParentCell()) return {{"error", "No game is loaded"}};
        std::string problem;
        auto* actor = FindRef(actorText, problem);
        if (!actor) return {{"error", problem}};
        RE::TESObjectREFR* target = nullptr;
        if (!targetText.empty() && !(target = FindRef(targetText, problem))) return {{"error", problem}};

        json out = {{"record", Ref(form)}};
        out["record"]["type"] = std::string(RE::FormTypeToString(form->GetFormType()));
        json parts = json::array();
        std::size_t left = 0;
        Who who{ actor, target };
        bool added = false;   // the last add made a part: only then is parts.back() its own
        auto add = [&](const RE::TESCondition& list, const std::string& name) -> std::optional<bool> {
            added = false;
            if (!list.head && failedOnly) return true;
            if (parts.size() >= static_cast<std::size_t>(limit)) { ++left; return std::nullopt; }
            std::optional<bool> r;
            parts.push_back(ExplainList(list, who, name, failedOnly, r));
            added = true;
            return r;
        };
        auto both = [](std::optional<bool> a, std::optional<bool> b) -> std::optional<bool> {
            if ((a && !*a) || (b && !*b)) return false;
            return a && b ? std::optional(true) : std::nullopt;
        };
        auto verdict = [](std::optional<bool> v) { return v ? json(*v) : json("depends"); };
        std::optional<bool> questLets = true;   // the quest runs and its own dialogue conditions hold
        auto topicInfo = [&](RE::TESTopicInfo* info, const std::string& name) {
            const auto r = add(info->objConditions, name);
            const bool said = info->saidOnce && info->data.flags.any(RE::TOPIC_INFO_DATA::TOPIC_INFO_FLAGS::kSayOnce);
            if (said && added) parts.back()["alreadySaid"] = "say-once line, already said";
            return both(both(r, questLets), !said);
        };
        auto dialogueQuest = [&](RE::TESTopic* topic) {
            who.quest = topic ? topic->ownerQuest : nullptr;
            if (!topic) return;
            out["topic"] = Ref(topic);
            if (!who.quest) return;
            out["quest"] = QuestState(who.quest);
            if (!Helpers::QuestRunning(who.quest)) {
                out["blocked"] = "the quest is not running, so none of its lines can be said";
                questLets = false;
            }
            if (who.quest->objConditions.head) {
                const auto r = add(who.quest->objConditions, "the quest's own dialogue conditions (every line needs them)");
                out["questDialogueConditions"] = verdict(r);
                questLets = both(questLets, r);
            }
        };

        std::string roles = "subject = actor";
        if (auto* magic = form->As<RE::MagicItem>()) {
            if (!who.target) who.target = actor;
            roles = "subject = who the effect lands on (actor), target = the caster";
            int n = 0;
            json effects = json::array();
            for (auto* e : magic->effects) {
                ++n;
                if (!e || !e->baseEffect) continue;
                const std::string name = std::format("effect {}: {}", n, FormText(e->baseEffect));
                std::optional<bool> a = true, b = true;
                if (e->conditions.head) a = add(e->conditions, name + " (on this item)");
                if (e->baseEffect->conditions.head) b = add(e->baseEffect->conditions, name + " (on the magic effect)");
                effects.push_back({{"effect", FormText(e->baseEffect)}, {"applies", verdict(both(a, b))}});
            }
            out["effects"] = std::move(effects);
        } else if (auto* effect = form->As<RE::EffectSetting>()) {
            if (!who.target) who.target = actor;
            roles = "subject = who the effect lands on (actor), target = the caster";
            out["applies"] = verdict(add(effect->conditions, "the magic effect"));
        } else if (auto* info = form->As<RE::TESTopicInfo>()) {
            if (!who.target) who.target = player;
            roles = "subject = the speaker (actor), target = who they talk to";
            dialogueQuest(info->parentTopic);
            out["canSay"] = verdict(topicInfo(info, "the line"));
        } else if (auto* topic = form->As<RE::TESTopic>()) {
            if (!who.target) who.target = player;
            roles = "subject = the speaker (actor), target = who they talk to";
            dialogueQuest(topic);
            json lines = json::array();
            for (std::uint32_t i = 0; topic->topicInfos && i < topic->numTopicInfos; ++i) {
                auto* line = topic->topicInfos[i];
                if (!line || !Helpers::FormReadable(line)) continue;
                const auto r = topicInfo(line, "line " + Hex(line->GetFormID()));
                if (!r || *r) lines.push_back({{"line", Hex(line->GetFormID())}, {"canSay", verdict(r)}});
            }
            out["linesInTopic"] = topic->numTopicInfos;
            if (!topic->numTopicInfos) out["note"] = who.quest && !Helpers::QuestRunning(who.quest) ? "the lines are not loaded: the game loads them when the quest starts" : "the game has no lines loaded for this topic";
            out["linesPossible"] = std::move(lines);
        } else if (auto* pack = form->As<RE::TESPackage>()) {
            who.quest = pack->ownerQuest;
            if (who.quest) out["quest"] = QuestState(who.quest);
            RE::TESCustomPackageData* custom = nullptr;
            if (const auto type = pack->packData.packType.get(); (type == RE::PACKAGE_PROCEDURE_TYPE::kPackage || type == RE::PACKAGE_PROCEDURE_TYPE::kPackageTemplate) && pack->data)
                custom = static_cast<RE::TESCustomPackageData*>(pack->data);
            if (custom) who.package = &custom->data;
            roles = "subject = who runs it (actor), target = as given";
            out["conditionsHold"] = verdict(add(pack->packConditions, "the package"));
            if (auto* parent = custom ? custom->templateParent : nullptr; parent && Helpers::FormReadable(parent) && parent->packConditions.head)
                out["templateConditionsHold"] = verdict(add(parent->packConditions, "its template " + FormText(parent)));
            if (const auto& s = pack->packSched.psData; s.hour >= 0)
                out["schedule"] = {{"startHour", s.hour}, {"durationMinutes", s.duration}, {"note", "the schedule must fit as well"}};
            if (auto* a = actor->As<RE::Actor>()) if (auto* cur = a->GetCurrentPackage()) out["runningNow"] = Ref(cur);
        } else if (auto* perk = form->As<RE::BGSPerk>()) {
            roles = "subject = the perk's owner (actor); an entry's later tabs ask about target, a weapon, a spell or an item instead";
            if (auto* a = actor->As<RE::Actor>()) out["hasPerk"] = a->HasPerk(perk);
            out["requirementsMet"] = verdict(add(perk->perkConditions, "to take the perk"));
            int n = 0;
            for (auto* entry : perk->perkEntries) {
                ++n;
                if (!entry || entry->GetType() != RE::PERK_ENTRY_TYPE::kEntryPoint) continue;
                auto* ep = static_cast<RE::BGSEntryPointPerkEntry*>(entry);
                const auto point = static_cast<std::uint32_t>(ep->entryData.entryPoint.underlying());
                const std::string name = std::format("entry {}: {}", n, point < std::size(kEntryPoints) ? kEntryPoints[point] : "?");
                for (std::uint32_t tab = 0; tab < ep->conditions.size(); ++tab) {
                    const auto& list = ep->conditions[tab];
                    if (!list.head) continue;
                    if (tab == 0) { add(list, name + ", perk owner"); continue; }
                    const Who keep = who;
                    who.subject = target;
                    add(list, name + std::format(", tab {}", tab + 1));
                    who = keep;
                    if (added && target) parts.back()["about"] = "answered for target; when this tab is about a weapon, spell or item the answer does not count";
                    if (added && !target) {   // whatever this tab is about was not given
                        parts.back()["passes"] = "unknown";
                        parts.back()["note"] = "asks about something other than the owner: give target when it is a person";
                        parts.back().erase("failing");
                        parts.back().erase("disagrees");
                        if (parts.back().contains("conditions"))
                            for (auto& row : parts.back()["conditions"]) { row.erase("value"); row.erase("note"); row["pass"] = "unknown"; }
                    }
                }
            }
        } else if (auto* quest = form->As<RE::TESQuest>()) {
            who.quest = quest;
            out["quest"] = QuestState(quest);
            if (quest->objConditions.head) add(quest->objConditions, "dialogue conditions (every line of the quest)");
            if (quest->storyManagerConditions.head) add(quest->storyManagerConditions, "story manager conditions");
            std::vector<std::pair<const RE::TESCondition*, std::string>> aliases;
            {
                RE::BSReadLockGuard lock(quest->aliasAccessLock);
                for (auto* a : quest->aliases) {
                    if (!a || !a->QType().c_str() || std::string_view(a->QType().c_str()) != "Ref") continue;
                    if (auto* c = static_cast<RE::BGSRefAlias*>(a)->conditions; c && c->head)
                        aliases.emplace_back(c, std::format("could this actor fill alias {} {}", a->aliasID, Helpers::Utf8(a->aliasName.c_str())));
                }
            }
            for (auto& [c, name] : aliases) add(*c, name);
        } else if (auto* scene = form->As<RE::BGSScene>()) {
            who.quest = scene->parentQuest;
            if (who.quest) out["quest"] = QuestState(who.quest);
            roles = "subject = actor and target, both as given: the game may ask about somebody else";
            add(scene->conditions, "for the scene to go on repeating");
            int n = 0;
            for (auto* phase : scene->phases) {
                ++n;
                if (!phase) continue;
                if (phase->startConditions.head) add(phase->startConditions, std::format("phase {}: start", n));
                if (phase->completionConditions.head) add(phase->completionConditions, std::format("phase {}: complete", n));
            }
        } else if (auto* recipe = form->As<RE::BGSConstructibleObject>()) {
            if (!who.target) who.target = actor;
            out["shown"] = verdict(add(recipe->conditions, "the recipe"));
        } else if (auto* idle = form->As<RE::TESIdleForm>()) {
            int depth = 0;
            for (auto* i = idle; i && depth < 20; i = i->parentIdle, ++depth) add(i->conditions, (depth ? "parent idle " : "idle ") + FormText(i));
        } else if (auto* message = form->As<RE::BGSMessage>()) {
            who.quest = message->ownerQuest;
            for (auto* b : message->menuButtons) if (b) add(b->conditions, "button \"" + Helpers::Utf8(b->text.c_str()) + "\"");
        } else if (auto* screen = form->As<RE::TESLoadScreen>()) {
            add(screen->conditions, "the loading screen");
        } else if (auto* faction = form->As<RE::TESFaction>()) {
            roles = "subject = the vendor (actor), target = as given";
            if (auto* c = faction->vendorData.vendorConditions; c && c->head) add(*c, "to trade");
            else return {{"error", "This faction has no vendor conditions"}};
        } else {
            return {{"error", "No conditions are read for this record type (" + out["record"]["type"].get<std::string>() +
                              "). Supported: spell, enchantment, potion, scroll, ingredient, magic effect, dialogue line or topic, package, perk, quest, scene, recipe, idle, message, loading screen, vendor faction"}};
        }
        out["actor"] = Ref(actor);
        if (who.target) out["target"] = Ref(who.target);
        out["roles"] = roles;
        if (targetText.empty() && who.target == actor && form->As<RE::BGSConstructibleObject>() == nullptr && !form->As<RE::TESFaction>())
            out["assumed"] = "the caster is the actor too: give target for somebody else's spell";
        if (left) out["partsLeftOut"] = left;
        out["parts"] = std::move(parts);
        return out;
    }
}
