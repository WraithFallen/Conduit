#pragma once

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <cctype>
#include <excpt.h>
#include <stdexcept>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include <nlohmann/json.hpp>

namespace Conduit::Helpers {

    using json = nlohmann::json;

    // CommonLib's ControlMap has 17 contexts. The Creations menu added one in 1.6.1130, so everything after the context table
    // sits 8 bytes later from there on; 1.6.640 and older 1.6 builds still have 17.
    inline std::uint32_t ControlMapShift() {
        return offsetof(RE::ControlMap, textEntryCount) == 0x120 && REL::Module::get().version() >= REL::Version(1, 6, 1130, 0) ? 8 : 0;
    }

    // Commands that call the engine by a 1.6 Address Library number: on 1.5.97 the same number is another function.
    inline std::string NeedsAE() { return REL::Module::IsAE() ? std::string{} : std::string("This command needs Skyrim 1.6 (its engine addresses are not known for 1.5.97 or VR)"); }

    // ==================== Form ID / Actor Value Helpers ====================

    // std::stoul alone stops at the first non-hex character, so "0001397Eoops" selected 0x1397E and
    // a name like "Forsworn" parsed as 0xF. Whole-string check, from SkyLink upstream v1.7.0 Helpers.h (MIT). Optional
    // surrounding spaces and a 0x prefix are allowed; anything else throws std::invalid_argument, as stoul did on garbage.
    inline RE::FormID ParseFormId(const std::string& text) {
        const std::size_t start = text.find_first_not_of(" \t");
        const std::size_t end = text.find_last_not_of(" \t");
        if (start == std::string::npos) throw std::invalid_argument("empty FormID");
        std::string hex = text.substr(start, end - start + 1);
        if (hex.size() > 2 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) hex = hex.substr(2);
        if (hex.empty() || hex.size() > 8 ||
            !std::all_of(hex.begin(), hex.end(), [](unsigned char c) { return std::isxdigit(c) != 0; })) {
            throw std::invalid_argument("not a FormID: " + text);
        }
        return static_cast<RE::FormID>(std::stoul(hex, nullptr, 16));
    }

    // game and mod strings are in the game's code page (Windows-1252 for most languages), not UTF-8, and
    // nlohmann's dump throws on invalid UTF-8. Valid UTF-8 is kept; anything else is read as Windows-1252. From SkyLink
    // upstream v1.7.0 Helpers.h (MIT; their BUG-083).
    inline std::string Utf8(const char* text) {
        if (!text) return {};
        const auto* p = reinterpret_cast<const unsigned char*>(text);
        bool valid = true;
        for (std::size_t i = 0; p[i];) {
            const unsigned char c = p[i];
            const int extra = c < 0x80 ? 0 : (c >> 5) == 0x6 ? 1 : (c >> 4) == 0xE ? 2 : (c >> 3) == 0x1E ? 3 : -1;
            if (extra < 0) { valid = false; break; }
            for (int k = 1; k <= extra; ++k) {
                if ((p[i + k] & 0xC0) != 0x80) { valid = false; break; }
            }
            if (!valid) break;
            i += extra + 1;
        }
        if (valid) return text;
        static const char16_t k80[32] = {0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
                                         0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD, 0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
                                         0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178};
        std::string out;
        for (std::size_t i = 0; p[i]; ++i) {
            const unsigned cp = p[i] < 0x80 ? p[i] : p[i] < 0xA0 ? k80[p[i] - 0x80] : p[i];
            if (cp < 0x80) out += static_cast<char>(cp);
            else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
            else { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        }
        return out;
    }

    inline std::optional<RE::ActorValue> ResolveActorValue(const std::string& attribute) {
        static const std::unordered_map<std::string, RE::ActorValue> map = {
            {"health", RE::ActorValue::kHealth}, {"magicka", RE::ActorValue::kMagicka},
            {"stamina", RE::ActorValue::kStamina}, {"carryweight", RE::ActorValue::kCarryWeight},
            {"speedmult", RE::ActorValue::kSpeedMult}, {"onehanded", RE::ActorValue::kOneHanded},
            {"twohanded", RE::ActorValue::kTwoHanded}, {"archery", RE::ActorValue::kArchery},
            {"block", RE::ActorValue::kBlock}, {"smithing", RE::ActorValue::kSmithing},
            {"heavyarmor", RE::ActorValue::kHeavyArmor}, {"lightarmor", RE::ActorValue::kLightArmor},
            {"pickpocket", RE::ActorValue::kPickpocket}, {"lockpicking", RE::ActorValue::kLockpicking},
            {"sneak", RE::ActorValue::kSneak}, {"alchemy", RE::ActorValue::kAlchemy},
            {"speech", RE::ActorValue::kSpeech}, {"alteration", RE::ActorValue::kAlteration},
            {"conjuration", RE::ActorValue::kConjuration}, {"destruction", RE::ActorValue::kDestruction},
            {"illusion", RE::ActorValue::kIllusion}, {"restoration", RE::ActorValue::kRestoration},
            {"enchanting", RE::ActorValue::kEnchanting},
        };
        std::string low = attribute;
        for (auto& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        auto it = map.find(low);
        if (it != map.end()) return it->second;
        // any other name the game knows (Aggression, Variable07, ...); its lookup ignores case
        if (auto* list = RE::ActorValueList::GetSingleton(); list && !attribute.empty())
            if (const auto av = list->LookupActorValueByName(attribute); av != RE::ActorValue::kNone) return av;
        return std::nullopt;
    }

    // ==================== EditorIDs ====================

    // The game keeps EditorIDs only for some record types (a static or a container answers ""); powerofthree's Tweaks keeps
    // them all and exports a lookup. Engine first, then that export when the mod is loaded.
    inline std::string EditorId(const RE::TESForm* form) {
        if (!form) return {};
        if (const char* e = form->GetFormEditorID(); e && *e) return Utf8(e);
        using fn_t = const char* (*)(std::uint32_t);
        static const auto fn = []() -> fn_t {
            const auto mod = REX::W32::GetModuleHandleW(L"po3_Tweaks");
            return mod ? reinterpret_cast<fn_t>(REX::W32::GetProcAddress(mod, "GetFormEditorID")) : nullptr;
        }();
        const char* e = fn ? fn(form->GetFormID()) : nullptr;
        return e ? Utf8(e) : std::string{};
    }

    // The plugin that DEFINES a form, from its FormID's load-order slot. Not GetFile(0): a placed ref's file list holds only
    // some of its plugins, so for a vanilla ref a mod overrides it named the mod (seen live, ref 000CA02F).
    inline const RE::TESFile* DefiningFile(const RE::TESForm* form) {
        auto* dh = RE::TESDataHandler::GetSingleton();
        if (!form || !dh) return nullptr;
        const auto id = form->GetFormID();
        const auto slot = id >> 24;
        if (slot == 0xFF) return nullptr;
        return slot == 0xFE ? dh->LookupLoadedLightModByIndex(static_cast<std::uint16_t>((id >> 12) & 0xFFF))
                            : dh->LookupLoadedModByIndex(static_cast<std::uint8_t>(slot));
    }

    // "0CA02F:Skyrim.esm", the spelling houseCARL takes; empty for a form made at runtime
    inline std::string RecordName(const RE::TESForm* form) {
        const auto* f = DefiningFile(form);
        if (!f) return {};
        const auto id = form->GetFormID();
        return std::format("{:06X}:{}", (id >> 24) == 0xFE ? id & 0xFFF : id & 0xFFFFFF, f->GetFilename());
    }

    // The game's own GetQuestRunning: enabled, not waiting on its first stage, no start-up task pending. NOT
    // CommonLib's TESQuest::IsRunning, which leaves out "enabled" and said true for 1,199 of 1,200 topics' quests.
    inline bool QuestRunning(const RE::TESQuest* quest) {
        return quest && quest->data.flags.any(RE::QuestFlag::kEnabled) && quest->data.flags.none(RE::QuestFlag::kStageWait) && !quest->promoteTask;
    }

    // ==================== Actor Values ====================

    // The maximum the game's own bars use: base + permanent modifiers (perks, gear, racial bonuses) + temporary ones
    // (potions, spells). GetBaseActorValue alone gave "magicka 150 of 100" on a Breton. From SkyLink upstream v1.7.0
    // (MIT; their BUG-015); our CommonLibSSE-NG pin has no Actor::GetActorValueMax, so it is composed from the two parts.
    inline float ActorValueMax(RE::Actor* actor, RE::ActorValue av) {
        auto* avo = actor ? actor->AsActorValueOwner() : nullptr;
        if (!avo) return 0.0f;
        return avo->GetPermanentActorValue(av) + actor->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, av);
    }

    // ==================== Actor Resolution ====================

    inline RE::Actor* ResolveActor(const std::string& refId = "") {
        if (refId.empty() || refId == "player") {
            return RE::PlayerCharacter::GetSingleton();
        }
        auto* form = RE::TESForm::LookupByID(ParseFormId(refId));
        return form ? form->As<RE::Actor>() : nullptr;
    }

    // ==================== Name Resolution ====================

    inline std::string GetRefName(RE::TESObjectREFR* ref) {
        if (!ref) return "unknown";
        auto name = ref->GetName();
        return (name && name[0]) ? name : std::format("{:08X}", ref->GetFormID());
    }

    inline std::string GetFormName(RE::FormID formId) {
        auto* form = RE::TESForm::LookupByID(formId);
        if (!form) return std::format("{:08X}", formId);
        auto name = form->GetName();
        return (name && name[0]) ? name : std::format("{:08X}", formId);
    }

    // ==================== Spell / Magic Helpers ====================

    inline std::string ActorValueToSchool(RE::ActorValue av) {
        switch (av) {
            case RE::ActorValue::kAlteration: return "Alteration";
            case RE::ActorValue::kConjuration: return "Conjuration";
            case RE::ActorValue::kDestruction: return "Destruction";
            case RE::ActorValue::kIllusion: return "Illusion";
            case RE::ActorValue::kRestoration: return "Restoration";
            case RE::ActorValue::kEnchanting: return "Enchanting";
            default: return "Other";
        }
    }

    inline std::string SpellTypeToString(RE::MagicSystem::SpellType type) {
        switch (type) {
            case RE::MagicSystem::SpellType::kSpell: return "spell";
            case RE::MagicSystem::SpellType::kDisease: return "disease";
            case RE::MagicSystem::SpellType::kPower: return "power";
            case RE::MagicSystem::SpellType::kLesserPower: return "lesserPower";
            case RE::MagicSystem::SpellType::kAbility: return "ability";
            case RE::MagicSystem::SpellType::kPoison: return "poison";
            case RE::MagicSystem::SpellType::kAddiction: return "addiction";
            case RE::MagicSystem::SpellType::kVoicePower: return "shout";
            default: return "other";
        }
    }

    // ==================== Console Output Capture ====================
    //
    // Best-effort capture via lastMessage. Console output is not reliably
    // captured — commands execute silently via CompileAndRun without writing
    // to ConsoleLog. Use dedicated query tools instead of relying on console
    // output (GetPlayerInfo, GetSkillLevels, GetQuestStages, etc.).

    inline void ClearConsoleOutput() {
        auto* console = RE::ConsoleLog::GetSingleton();
        if (console) {
            std::memset(console->lastMessage, 0, sizeof(console->lastMessage));
        }
    }

    inline std::string CaptureConsoleOutput() {
        auto* console = RE::ConsoleLog::GetSingleton();
        if (!console) return "";
        return std::string(console->lastMessage);
    }

    // Full multi-line capture: ConsoleLog::buffer is the console history (lastMessage holds
    // only the LAST line, which is why `help` returned just its header). Snapshot the length
    // before the command and return what was appended after it.
    inline std::size_t ConsoleBufferSize() {
        auto* console = RE::ConsoleLog::GetSingleton();
        return console ? console->buffer.size() : 0;
    }

    inline std::string ConsoleBufferSince(std::size_t start) {
        constexpr std::size_t kMax = 64 * 1024;
        auto* console = RE::ConsoleLog::GetSingleton();
        if (!console) return "";
        const char* data = console->buffer.c_str();
        std::size_t size = console->buffer.size();
        if (!data || size == 0) return "";
        if (start > size) start = size > kMax ? size - kMax : 0;  // buffer was trimmed mid-command
        std::string out(data + start, size - start);
        if (out.size() > kMax) out = out.substr(out.size() - kMax);
        return out;
    }

    // ==================== Game State Safety Check ====================
    //
    // Check if the game is in a safe state for executing commands.
    // Returns a JSON object with safety status and active risk flags.

    struct GameSafetyState {
        bool safe = true;
        bool isLoading = false;
        bool isPaused = false;
        bool isInCombat = false;
        bool isInKillMove = false;
        bool isInDialogue = false;
        bool isInScene = false;
        bool isMenuOpen = false;
        bool isSaving = false;
        std::string warning;
    };

    inline GameSafetyState CheckGameSafety() {
        GameSafetyState state;

        auto* ui = RE::UI::GetSingleton();
        if (ui) {
            state.isPaused = ui->GameIsPaused();
            state.isSaving = !ui->IsSavingAllowed();  // if saving not allowed, save is in progress
            state.isMenuOpen = ui->IsMenuOpen("Loading Menu");
            state.isLoading = state.isMenuOpen;

            // Check for dialogue
            if (ui->IsMenuOpen("Dialogue Menu")) {
                state.isInDialogue = true;
            }
        }

        auto* player = RE::PlayerCharacter::GetSingleton();
        if (player) {
            state.isInCombat = player->IsInCombat();
            state.isInKillMove = player->IsInKillMove();
        }

        // Determine overall safety
        if (state.isLoading) {
            state.safe = false;
            state.warning = "Game is loading — commands will crash";
        } else if (state.isInKillMove) {
            state.safe = false;
            state.warning = "Player is in a kill move — commands may crash";
        } else if (state.isSaving) {
            state.safe = false;
            state.warning = "Game is saving — commands may corrupt save";
        }

        return state;
    }

    // ==================== Session game count ====================
    // A NEW game started in a process that already ran a game (a loaded save or an earlier new game) does not get a
    // clean Papyrus VM: property and alias binds can fail in bulk (vanilla quests binding to themselves included), so a
    // quest test on that game is unreliable. Main.cpp counts
    // game starts from the SKSE messages; get_game_safety reports it so a test recipe can refuse the session.
    struct SessionGames {
        int started = 0;             // successful loads + new games in this process
        bool staleNewGame = false;   // a new game began after an earlier game in this process
    };
#ifdef CONDUIT_LOGIC
    // the host counts game starts; the logic DLL reads the host's numbers (LogicSide.cpp).
    SessionGames& SessionFromHost();
    inline SessionGames& Session() { return SessionFromHost(); }
    inline SessionGames& SessionUnused() {
#else
    inline SessionGames& Session() {
#endif
        static SessionGames s;
        return s;
    }

    inline json GetGameSafetyJson() {
        auto state = CheckGameSafety();
        json result;
        result["gamesThisProcess"] = Session().started;
        result["staleNewGame"] = Session().staleNewGame;
        if (Session().staleNewGame)
            result["sessionWarning"] = "new game started after an earlier game in this process: script binding is "
                                       "broken list-wide; quit and relaunch Skyrim before testing";
        result["safe"] = state.safe;
        result["isLoading"] = state.isLoading;
        result["isPaused"] = state.isPaused;
        result["isInCombat"] = state.isInCombat;
        result["isInKillMove"] = state.isInKillMove;
        result["isInDialogue"] = state.isInDialogue;
        result["isSaving"] = state.isSaving;
        if (!state.warning.empty()) result["warning"] = state.warning;
        return result;
    }

    // ==================== Console Command Execution ====================
    //
    // Console command execution approach adapted from ConsoleUtilSSE by VersuchDrei
    // (https://github.com/VersuchDrei/ConsoleUtilSSE, MIT License)
    //
    // Key insight: CommonLibSSE-NG's Script::CompileAndRun() uses a relocation that
    // crashes on game versions >= 1.6.1130. ConsoleUtilSSE uses a version-conditional
    // relocation (441582 for patch >= 1130) that works correctly.

    inline void CompileAndRunImpl(RE::Script* script, RE::ScriptCompiler* compiler,
        RE::COMPILER_NAME name, RE::TESObjectREFR* targetRef) {
        using func_t = decltype(CompileAndRunImpl);
        REL::Relocation<func_t> func{
            RELOCATION_ID(21416, REL::Module::get().version().patch() < 1130 ? 21890 : 441582)
        };
        return func(script, compiler, name, targetRef);
    }

    inline void CompileAndRunSafe(RE::Script* script, RE::TESObjectREFR* targetRef,
        RE::COMPILER_NAME name = RE::COMPILER_NAME::kSystemWindowCompiler) {
        RE::ScriptCompiler compiler;
        CompileAndRunImpl(script, &compiler, name, targetRef);
    }

    // The engine's form
    // maps can hold a pointer to a form whose memory was freed / zeroed (a temporary form deleted after it was mapped).
    // A walk over every form that calls a virtual (GetName) on it can crash the game. Probe the vtable under SEH first,
    // and read the name under SEH into a buffer; a form that fails either is skipped, never dereferenced.
    inline bool FormReadable(const RE::TESForm* f) {
        if (!f) return false;
        __try {
            const auto* const* vp = reinterpret_cast<const std::uintptr_t* const*>(f);
            if (!*vp) return false;
            volatile std::uintptr_t first = (*vp)[0];
            (void)first;
            return !f->IsDeleted();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    inline bool SafeFormName(const RE::TESForm* f, char* buf, std::size_t n) {
        buf[0] = '\0';
        __try {
            const char* s = f->GetName();
            if (s) strncpy_s(buf, n, s, _TRUNCATE);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            buf[0] = '\0';
            return false;
        }
    }

    // SEH wrapper for safety
    inline bool RunScriptSEH(RE::Script* script, RE::TESObjectREFR* targetRef) {
        __try {
            CompileAndRunSafe(script, targetRef);
            return true;
        } __except(EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    inline json ExecuteConsoleCommand(const std::string& command) {
        // Console command execution using the approach from ConsoleUtilSSE
        // by VersuchDrei (https://github.com/VersuchDrei/ConsoleUtilSSE, MIT License)

        // Log safety state but don't block — individual functions handle their own fallbacks
        auto safety = CheckGameSafety();
        if (!safety.safe) {
            SKSE::log::warn("Command '{}' executing in unsafe state: {}", command, safety.warning);
        }

        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return {{"error", "Player not available"}};

        auto* factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
        if (!factory) return {{"error", "Script factory not available"}};

        auto* script = factory->Create();
        if (!script) return {{"error", "Failed to create script"}};

        ClearConsoleOutput();
        const std::size_t bufferStart = ConsoleBufferSize();

        // the console compiler reads a `<ref>.` prefix that starts with a DIGIT as a number,
        // so `0003C57D.enable` / `00012345.moveto player` fail "not found" while `E1BA9.moveto player` works. For such
        // a prefix, resolve the ref ourselves and run the rest of the command with it as the target, exactly as the
        // console does for a selected ref (prid). Prefixes starting with a letter (and `player.`) still go to the engine.
        RE::TESObjectREFR* target = player;
        std::string toRun = command;
        {
            const auto first = command.find_first_not_of(" \t");
            const auto dot = first == std::string::npos ? std::string::npos : command.find('.', first);
            if (dot != std::string::npos && dot > first && dot - first <= 8 &&
                std::isdigit(static_cast<unsigned char>(command[first]))) {
                const std::string tok = command.substr(first, dot - first);
                if (tok.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
                    auto* form = RE::TESForm::LookupByID(static_cast<RE::FormID>(std::stoul(tok, nullptr, 16)));
                    if (auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr) {
                        target = ref;
                        toRun = command.substr(dot + 1);
                        SKSE::log::info("Command '{}': ref prefix {} resolved natively, running '{}' on it", command,
                                        tok, toRun);
                    }
                }
            }
        }

        script->SetCommand(toRun);
        bool ok = RunScriptSEH(script, target);

        std::string output = ConsoleBufferSince(bufferStart);
        const char* outputSource = "buffer";
        if (output.empty()) { output = CaptureConsoleOutput(); outputSource = "lastMessage"; }

        if (!ok) {
            SKSE::log::error("Command '{}' caused an access violation — caught by SEH", command);
            return {{"error", "Command failed (caught safely): " + command},
                    {"command", command},
                    {"partialOutput", output}};
        }

        SKSE::log::info("Command '{}' executed, output: '{}' ({} bytes)",
            command, output.substr(0, 100), output.size());

        json result;
        result["executed"] = true;
        result["command"] = command;
        if (!output.empty()) { result["output"] = output; result["outputSource"] = outputSource; }
        return result;
    }

    // Every readable reference of the loaded cells: the interior, else the attached grid cells. Never use CommonLib's
    // TES::ForEachReferenceInRange for this: it follows a worldspace pointer that can be stale (TESWorldSpace::GetSkyCell) and
    // crashed three times. build.ps1 refuses it.
    template <class F>
    void EachLoadedRef(F&& visit) {
        auto* tes = RE::TES::GetSingleton();
        if (!tes) return;
        auto walk = [&](RE::TESObjectCELL* cell) {
            if (!cell || !FormReadable(cell) || !cell->IsAttached()) return;
            cell->ForEachReference([&](RE::TESObjectREFR* ref) {
                if (ref && FormReadable(ref)) visit(ref);
                return RE::BSContainer::ForEachResult::kContinue;
            });
        };
        if (tes->interiorCell) walk(tes->interiorCell);
        else if (auto* grid = tes->gridCells)
            for (std::uint32_t x = 0; x < grid->length; ++x)
                for (std::uint32_t y = 0; y < grid->length; ++y) walk(grid->GetCell(x, y));
    }

}
