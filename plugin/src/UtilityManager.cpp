#include "UtilityManager.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include "TextureReload.h"
#include "WorldManager.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <functional>
#include <unordered_set>
#include <unordered_map>

namespace Conduit::UtilityManager {

    using json = nlohmann::json;

    json ShowNotification(const std::string& message) {
        RE::DebugNotification(message.c_str());
        return {{"shown", true}, {"message", message}};
    }

    // Replaces the "help" console command with a direct form database search.
    // Searches by name (case-insensitive substring match) with optional type filter.
    json SearchForms(const std::string& query, const std::string& formTypeFilter, int maxResults) {
        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) return {{"error", "Data handler not available"}};

        // Lowercase the query for case-insensitive matching
        std::string lowerQuery = query;
        std::transform(lowerQuery.begin(), lowerQuery.end(), lowerQuery.begin(), ::tolower);

        // Map filter string to FormTypes to search
        struct FormTypeEntry {
            RE::FormType type;
            const char* label;
        };

        std::vector<FormTypeEntry> typesToSearch;

        std::string lowerFilter = formTypeFilter;
        std::transform(lowerFilter.begin(), lowerFilter.end(), lowerFilter.begin(), ::tolower);

        if (lowerFilter.empty() || lowerFilter == "all") {
            typesToSearch = {
                {RE::FormType::Weapon, "weapon"}, {RE::FormType::Armor, "armor"},
                {RE::FormType::AlchemyItem, "potion"}, {RE::FormType::Ingredient, "ingredient"},
                {RE::FormType::Book, "book"}, {RE::FormType::Misc, "misc"},
                {RE::FormType::Ammo, "ammo"}, {RE::FormType::SoulGem, "soulgem"},
                {RE::FormType::KeyMaster, "key"}, {RE::FormType::Scroll, "scroll"},
                {RE::FormType::Spell, "spell"}, {RE::FormType::Perk, "perk"},
                {RE::FormType::Quest, "quest"}, {RE::FormType::NPC, "npc"},
                {RE::FormType::Race, "race"}, {RE::FormType::Enchantment, "enchantment"},
                {RE::FormType::Shout, "shout"}, {RE::FormType::WordOfPower, "wordofpower"},
                {RE::FormType::Location, "location"},
            };
        } else if (lowerFilter == "weapon" || lowerFilter == "weap") {
            typesToSearch = {{RE::FormType::Weapon, "weapon"}};
        } else if (lowerFilter == "armor" || lowerFilter == "armo") {
            typesToSearch = {{RE::FormType::Armor, "armor"}};
        } else if (lowerFilter == "potion" || lowerFilter == "alch") {
            typesToSearch = {{RE::FormType::AlchemyItem, "potion"}};
        } else if (lowerFilter == "book") {
            typesToSearch = {{RE::FormType::Book, "book"}};
        } else if (lowerFilter == "misc") {
            typesToSearch = {{RE::FormType::Misc, "misc"}};
        } else if (lowerFilter == "ingredient" || lowerFilter == "ingr") {
            typesToSearch = {{RE::FormType::Ingredient, "ingredient"}};
        } else if (lowerFilter == "ammo") {
            typesToSearch = {{RE::FormType::Ammo, "ammo"}};
        } else if (lowerFilter == "key") {
            typesToSearch = {{RE::FormType::KeyMaster, "key"}};
        } else if (lowerFilter == "spell" || lowerFilter == "spel") {
            typesToSearch = {{RE::FormType::Spell, "spell"}};
        } else if (lowerFilter == "perk") {
            typesToSearch = {{RE::FormType::Perk, "perk"}};
        } else if (lowerFilter == "quest" || lowerFilter == "qust") {
            typesToSearch = {{RE::FormType::Quest, "quest"}};
        } else if (lowerFilter == "npc" || lowerFilter == "npc_") {
            typesToSearch = {{RE::FormType::NPC, "npc"}};
        } else if (lowerFilter == "enchantment" || lowerFilter == "ench") {
            typesToSearch = {{RE::FormType::Enchantment, "enchantment"}};
        } else if (lowerFilter == "shout" || lowerFilter == "shou") {
            typesToSearch = {{RE::FormType::Shout, "shout"}};
        } else if (lowerFilter == "location" || lowerFilter == "lctn") {
            typesToSearch = {{RE::FormType::Location, "location"}};
        } else if (lowerFilter == "scroll" || lowerFilter == "scrl") {
            typesToSearch = {{RE::FormType::Scroll, "scroll"}};
        } else if (lowerFilter == "soulgem" || lowerFilter == "slgm") {
            typesToSearch = {{RE::FormType::SoulGem, "soulgem"}};
        } else if (lowerFilter == "idle" || lowerFilter == "animation") {
            typesToSearch = {{RE::FormType::Idle, "idle"}};
        } else if (lowerFilter == "race") {
            typesToSearch = {{RE::FormType::Race, "race"}};
        } else if (lowerFilter == "faction") {
            typesToSearch = {{RE::FormType::Faction, "faction"}};
        } else if (lowerFilter == "worldspace") {
            typesToSearch = {{RE::FormType::WorldSpace, "worldspace"}};
        } else if (lowerFilter == "cell") {
            typesToSearch = {{RE::FormType::Cell, "cell"}};
        } else if (lowerFilter == "container" || lowerFilter == "cont") {
            typesToSearch = {{RE::FormType::Container, "container"}};
        } else if (lowerFilter == "activator" || lowerFilter == "acti") {
            typesToSearch = {{RE::FormType::Activator, "activator"}};
        } else if (lowerFilter == "furniture" || lowerFilter == "furn") {
            typesToSearch = {{RE::FormType::Furniture, "furniture"}};
        } else if (lowerFilter == "door") {
            typesToSearch = {{RE::FormType::Door, "door"}};
        } else if (lowerFilter == "flora") {
            typesToSearch = {{RE::FormType::Flora, "flora"}};
        } else if (lowerFilter == "music" || lowerFilter == "musc") {
            typesToSearch = {{RE::FormType::MusicType, "music"}};
        } else if (lowerFilter == "keyword" || lowerFilter == "kywd") {
            typesToSearch = {{RE::FormType::Keyword, "keyword"}};
        } else if (lowerFilter == "magiceffect" || lowerFilter == "mgef") {
            typesToSearch = {{RE::FormType::MagicEffect, "magiceffect"}};
        } else if (lowerFilter == "headpart" || lowerFilter == "hdpt") {
            typesToSearch = {{RE::FormType::HeadPart, "headpart"}};
        } else if (lowerFilter == "eyes") {
            typesToSearch = {{RE::FormType::Eyes, "eyes"}};
        } else if (lowerFilter == "outfit" || lowerFilter == "otft") {
            typesToSearch = {{RE::FormType::Outfit, "outfit"}};
        } else if (lowerFilter == "voicetype" || lowerFilter == "vtyp") {
            typesToSearch = {{RE::FormType::VoiceType, "voicetype"}};
        } else if (lowerFilter == "class" || lowerFilter == "clas") {
            typesToSearch = {{RE::FormType::Class, "class"}};
        } else if (lowerFilter == "combatstyle") {
            typesToSearch = {{RE::FormType::CombatStyle, "combatstyle"}};
        } else if (lowerFilter == "wordofpower" || lowerFilter == "woop") {
            typesToSearch = {{RE::FormType::WordOfPower, "wordofpower"}};
        } else if (lowerFilter == "scene" || lowerFilter == "scen") {
            typesToSearch = {{RE::FormType::Scene, "scene"}};
        } else if (lowerFilter == "relationship" || lowerFilter == "rela") {
            typesToSearch = {{RE::FormType::Relationship, "relationship"}};
        } else if (lowerFilter == "constructible" || lowerFilter == "cobj" || lowerFilter == "recipe") {
            typesToSearch = {{RE::FormType::ConstructibleObject, "recipe"}};
        } else if (lowerFilter == "projectile" || lowerFilter == "proj") {
            typesToSearch = {{RE::FormType::Projectile, "projectile"}};
        } else if (lowerFilter == "light") {
            typesToSearch = {{RE::FormType::Light, "light"}};
        } else if (lowerFilter == "global" || lowerFilter == "glob") {
            typesToSearch = {{RE::FormType::Global, "global"}};
        } else if (auto sig = lowerFilter.size() == 4 ? RE::StringToFormType(lowerFilter) : RE::FormType::None;
                   sig != RE::FormType::None || lowerFilter == "static") {
            // Any record signature (STAT, REFR, MSTT, TREE, ...): the named list above is not exhaustive.
            if (sig == RE::FormType::None) sig = RE::FormType::Static;
            typesToSearch = {{sig, RE::FormTypeToString(sig).data()}};
        } else {
            // SkyLink upstream BUG-062 (MIT): an unknown type used to search a few common types silently; say so instead.
            return {{"error", "Unknown type '" + formTypeFilter + "': use all, a type name, or a 4-letter record signature (CELL, STAT, ...)"}};
        }

        json results = json::array();
        int count = 0;

        // Debug: log form array size for the requested type
        for (auto& [ft, lb] : typesToSearch) {
            try {
                auto& fa = dataHandler->GetFormArray(ft);
                SKSE::log::info("SearchForms: type '{}' has {} forms (formArray)", lb, fa.size());

                // For idle forms with empty array, count from global map
                if (ft == RE::FormType::Idle && fa.empty()) {
                    const auto& [allForms, lock] = RE::TESForm::GetAllForms();
                    RE::BSReadLockGuard readLock(lock);
                    int idleCount = 0, logged = 0;
                    if (allForms) {
                        for (auto& [id, f] : *allForms) {
                            if (Helpers::FormReadable(f) && f->GetFormType() == RE::FormType::Idle) {
                                idleCount++;
                                if (logged < 3) {
                                    auto* idle = f->As<RE::TESIdleForm>();
                                    if (idle) {
                                        SKSE::log::info("  Idle {:08X}: name='{}' editorId='{}' animFile='{}' animEvent='{}'",
                                            idle->GetFormID(),
                                            idle->GetName() ? idle->GetName() : "(null)",
                                            idle->GetFormEditorID() ? idle->GetFormEditorID() : "(null)",
                                            idle->animFileName.c_str() ? idle->animFileName.c_str() : "(null)",
                                            idle->animEventName.c_str() ? idle->animEventName.c_str() : "(null)");
                                        logged++;
                                    }
                                }
                            }
                        }
                    }
                    SKSE::log::info("SearchForms: type '{}' has {} forms (global map fallback)", lb, idleCount);
                }
            } catch (...) {}
        }

        // Helper lambda: check if a form matches the query and add to results
        auto tryMatchForm = [&](RE::TESForm* form, RE::FormType formType, const char* label) -> bool {
            if (count >= maxResults) return false;
            if (!form) return false;

            try {
                const char* name = form->GetName();
                const char* editorId = form->GetFormEditorID();

                bool matched = false;
                if (name && name[0]) {
                    std::string lowerName(name);
                    std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(), ::tolower);
                    if (lowerName.find(lowerQuery) != std::string::npos) matched = true;
                }
                if (!matched && editorId && editorId[0]) {
                    std::string lowerEditorId(editorId);
                    std::transform(lowerEditorId.begin(), lowerEditorId.end(), lowerEditorId.begin(), ::tolower);
                    if (lowerEditorId.find(lowerQuery) != std::string::npos) matched = true;
                }

                // For idle forms, also search animation file/event names
                if (!matched && formType == RE::FormType::Idle) {
                    auto* idle = form->As<RE::TESIdleForm>();
                    if (idle) {
                        std::string animFile = idle->animFileName.c_str() ? idle->animFileName.c_str() : "";
                        std::string animEvent = idle->animEventName.c_str() ? idle->animEventName.c_str() : "";
                        std::string lowerFile = animFile;
                        std::string lowerEvent = animEvent;
                        std::transform(lowerFile.begin(), lowerFile.end(), lowerFile.begin(), ::tolower);
                        std::transform(lowerEvent.begin(), lowerEvent.end(), lowerEvent.begin(), ::tolower);
                        if ((!lowerFile.empty() && lowerFile.find(lowerQuery) != std::string::npos) ||
                            (!lowerEvent.empty() && lowerEvent.find(lowerQuery) != std::string::npos)) {
                            matched = true;
                        }
                    }
                }

                if (matched) {
                    json r;
                    r["formId"] = std::format("{:08X}", form->GetFormID());
                    r["name"] = name ? name : "";
                    r["editorId"] = editorId ? editorId : "";
                    r["type"] = label;

                    if (formType == RE::FormType::Idle) {
                        auto* idle = form->As<RE::TESIdleForm>();
                        if (idle) {
                            r["animFile"] = idle->animFileName.c_str() ? idle->animFileName.c_str() : "";
                            r["animEvent"] = idle->animEventName.c_str() ? idle->animEventName.c_str() : "";
                        }
                    }

                    results.push_back(r);
                    count++;
                    return true;
                }
            } catch (...) {}
            return false;
        };

        for (auto& [formType, label] : typesToSearch) {
            if (count >= maxResults) break;

            try {
                auto& forms = dataHandler->GetFormArray(formType);

                // Some form types (notably Idle) have empty form arrays in TESDataHandler.
                // Fall back to the global form map filtered by FormType.
                // SkyLink upstream BUG-062: cells too (interior cells live in their own list, so "cell" found nothing).
                if (forms.empty() && (formType == RE::FormType::Idle || formType == RE::FormType::Cell)) {
                    SKSE::log::info("SearchForms: formArray empty for '{}', falling back to global form map", label);
                    const auto& [allForms, lock] = RE::TESForm::GetAllForms();
                    RE::BSReadLockGuard readLock(lock);
                    if (allForms) {
                        for (auto& [id, form] : *allForms) {
                            if (count >= maxResults) break;
                            if (Helpers::FormReadable(form) && form->GetFormType() == formType) {
                                tryMatchForm(form, formType, label);
                            }
                        }
                    }
                    continue;
                }

                for (auto* form : forms) {
                    if (count >= maxResults) break;
                    tryMatchForm(form, formType, label);
                }
            } catch (...) {
                continue;
            }
        }

        json out = {{"results", results}, {"count", count}, {"query", query}};
        for (const auto& r : results) {
            if (r.value("editorId", std::string()).empty()) {
                out["editorIdNote"] = "The game drops most editor IDs after loading (powerofthree's Tweaks keeps them); "
                                      "an empty editorId isn't an error.";
                break;
            }
        }
        return out;
    }

    // Raw form lookup: resolves straight through the engine, never through the MergeMap,
    // and lists every file that defines or overrides the form (origin first, winner last).
    json LookupForm(const std::string& editorId, const std::string& formId,
                    const std::string& plugin, const std::string& localId) {
        auto parseHex = [](const std::string& s, RE::FormID& out) -> bool {
            try {
                std::size_t pos = 0;
                out = static_cast<RE::FormID>(std::stoul(s, &pos, 16));
                return pos == s.size();
            } catch (...) { return false; }
        };

        json result;
        RE::TESForm* form = nullptr;

        if (!editorId.empty()) {
            result["by"] = "editorId";
            result["editorIdQuery"] = editorId;
            form = RE::TESForm::LookupByEditorID(editorId);
            if (!form) {
                // Discriminates "not cached" (tiny map) from "really absent" (large map).
                const auto& [map, lock] = RE::TESForm::GetAllFormsByEditorID();
                [[maybe_unused]] const RE::BSReadWriteLock l{ lock };
                result["editorIdMapSize"] = map ? map->size() : 0;
            }
        } else if (!formId.empty()) {
            result["by"] = "formId";
            RE::FormID id = 0;
            if (!parseHex(formId, id)) return {{"error", "formId is not hex: " + formId}};
            form = RE::TESForm::LookupByID(id);
        } else {
            result["by"] = "plugin+localId";
            result["plugin"] = plugin;
            auto* dh = RE::TESDataHandler::GetSingleton();
            if (!dh) return {{"error", "Data handler not available"}};
            const RE::TESFile* file = dh->LookupLoadedModByName(plugin);
            if (!file) file = dh->LookupLoadedLightModByName(plugin);
            result["pluginLoaded"] = file != nullptr;
            result["pluginInstalled"] = dh->LookupModByName(plugin) != nullptr;
            RE::FormID local = 0;
            if (!parseHex(localId, local)) return {{"error", "localId is not hex: " + localId}};
            if (file) form = dh->LookupForm(local, plugin);
        }

        result["found"] = form != nullptr;
        if (!form) return result;

        result["formId"] = std::format("{:08X}", form->GetFormID());
        result["type"] = std::string(RE::FormTypeToString(form->GetFormType()));
        const char* edid = form->GetFormEditorID();
        // STAT / REFR keep their EditorID only in the lookup map, so a form found BY
        // EditorID came back with editorId "": echo the query that found it
        result["editorId"] = (edid && *edid) ? std::string(edid) : editorId;
        const char* name = form->GetName();
        result["name"] = name ? name : "";
        result["deleted"] = (form->GetFormFlags() & RE::TESForm::RecordFlags::kDeleted) != 0;

        json files = json::array();
        if (auto* arr = form->sourceFiles.array; arr) {
            for (auto* f : *arr) {
                if (!f) continue;
                files.push_back({{"name", std::string(f->GetFilename())},
                                 {"light", f->IsLight()},
                                 {"index", std::format("{:X}", f->GetPartialIndex())}});
            }
        }
        result["files"] = files;
        if (!files.empty()) {
            result["origin"] = files.front()["name"];
            result["winner"] = files.back()["name"];
            result["localId"] = std::format("{:06X}", form->GetLocalFormID());
        } else {
            result["note"] = "no source file (runtime-created form)";
        }
        return result;
    }

    json GetLoadedSKSEPlugins() {
        json plugins = json::array();

        // Scan SKSE plugins directory
        try {
            auto skyrimPath = std::filesystem::current_path();
            auto pluginsPath = skyrimPath / "Data" / "SKSE" / "Plugins";

            if (std::filesystem::exists(pluginsPath)) {
                for (auto& entry : std::filesystem::directory_iterator(pluginsPath)) {
                    if (entry.is_regular_file() && entry.path().extension() == ".dll") {
                        auto name = entry.path().filename().string();

                        json p;
                        p["name"] = name;
                        p["path"] = entry.path().string();
                        p["sizeBytes"] = entry.file_size();

                        // Flag known plugins with integration potential
                        std::string lowerName = name;
                        std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(), ::tolower);

                        if (lowerName.find("consoleutilsse") != std::string::npos ||
                            lowerName.find("consoleutil") != std::string::npos) {
                            p["integration"] = "console_commands";
                            p["note"] = "Can execute console commands reliably — potential fix for CompileAndRun issues";
                        } else if (lowerName.find("hdtsmp") != std::string::npos) {
                            p["integration"] = "physics";
                            p["note"] = "HDT-SMP physics — potential physics state queries";
                        } else if (lowerName.find("papyrusutil") != std::string::npos) {
                            p["integration"] = "papyrus_bridge";
                            p["note"] = "PapyrusUtil — file I/O and JSON storage from scripts";
                        } else if (lowerName.find("jcontainers") != std::string::npos) {
                            p["integration"] = "data_storage";
                            p["note"] = "JContainers — advanced data structures for scripts";
                        } else if (lowerName.find("po3_tweaks") != std::string::npos ||
                                   lowerName.find("powerofthree") != std::string::npos) {
                            p["integration"] = "engine_tweaks";
                            p["note"] = "powerofthree's Tweaks — extended engine functionality";
                        } else if (lowerName.find("skee") != std::string::npos ||
                                   lowerName.find("racemenu") != std::string::npos) {
                            p["integration"] = "appearance";
                            p["note"] = "RaceMenu/SKEE — advanced character appearance customization API";
                        } else if (lowerName.find("enb") != std::string::npos) {
                            p["integration"] = "graphics";
                            p["note"] = "ENB — graphics post-processing";
                        }

                        plugins.push_back(p);
                    }
                }
            }
        } catch (const std::exception& e) {
            return {{"error", std::string("Failed to scan plugins: ") + e.what()}};
        }

        return {{"plugins", plugins}, {"count", plugins.size()}};
    }

    json SaveGame(const std::string& saveName) {
        auto* saveLoadManager = RE::BGSSaveLoadManager::GetSingleton();
        if (!saveLoadManager) {
            return {{"error", "Save manager not available"}};
        }

        saveLoadManager->Save(saveName.c_str());
        RE::DebugNotification("Game Saved");
        return {{"saved", true}, {"saveName", saveName}};
    }

    json GetLoadOrder() {
        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) return {{"error", "Data handler not available"}};

        json mods = json::array();

        // Regular plugins (xx prefix)
        auto loadedModCount = dataHandler->GetLoadedModCount();
        auto** loadedMods = dataHandler->GetLoadedMods();
        for (std::uint8_t i = 0; i < loadedModCount; i++) {
            auto* mod = loadedMods[i];
            if (!mod) continue;

            json m;
            m["name"] = mod->fileName;
            m["index"] = i;
            m["prefix"] = std::format("{:02X}", i);
            m["type"] = "esp";
            mods.push_back(m);
        }

        // Light plugins (FExxx prefix)
        auto lightModCount = dataHandler->GetLoadedLightModCount();
        auto** lightMods = dataHandler->GetLoadedLightMods();
        for (std::uint16_t i = 0; i < lightModCount; i++) {
            auto* mod = lightMods[i];
            if (!mod) continue;

            json m;
            m["name"] = mod->fileName;
            m["index"] = i;
            m["prefix"] = std::format("FE{:03X}", i);
            m["type"] = "esl";
            mods.push_back(m);
        }

        return {{"mods", mods}, {"regularCount", loadedModCount}, {"lightCount", lightModCount}};
    }

    json GetModFormIdPrefix(const std::string& modName) {
        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) return {{"error", "Data handler not available"}};

        // Try regular mod first
        auto modIndex = dataHandler->GetLoadedModIndex(modName);
        if (modIndex.has_value()) {
            return {
                {"mod", modName},
                {"type", "esp"},
                {"index", modIndex.value()},
                {"prefix", std::format("{:02X}", modIndex.value())},
                {"formIdFormat", std::format("{:02X}xxxxxx", modIndex.value())}
            };
        }

        // Try light mod
        auto lightIndex = dataHandler->GetLoadedLightModIndex(modName);
        if (lightIndex.has_value()) {
            return {
                {"mod", modName},
                {"type", "esl"},
                {"index", lightIndex.value()},
                {"prefix", std::format("FE{:03X}", lightIndex.value())},
                {"formIdFormat", std::format("FE{:03X}xxx", lightIndex.value())}
            };
        }

        // SkyLink upstream BUG-013 (MIT): say why there is no prefix, and suggest active plugins with a similar name
        // (same base name first, then the rest in load order).
        auto lower = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        };
        if (const auto* known = dataHandler->LookupModByName(modName); known && known->GetCompileIndex() == 0xFF) {
            return {{"error", std::format("{} is installed but not active, so it has no load-order prefix. Enable it in MO2 "
                                          "and restart Skyrim.", known->GetFilename())}};
        }
        const auto wanted = lower(modName);
        const auto dot = wanted.rfind('.');
        const auto stem = dot == std::string::npos ? wanted : wanted.substr(0, dot);
        std::vector<std::string> exact, partial;
        for (auto* file : dataHandler->files) {
            if (!file || file->GetCompileIndex() == 0xFF) continue;
            const auto name = lower(std::string(file->GetFilename()));
            if (stem.empty() || name.find(stem) == std::string::npos) continue;
            const auto nameDot = name.rfind('.');
            (name.substr(0, nameDot) == stem ? exact : partial).emplace_back(file->GetFilename());
        }
        const std::size_t total = exact.size() + partial.size();
        std::vector<std::string> matches = exact;
        for (const auto& m : partial) {
            if (matches.size() >= 10) break;
            matches.push_back(m);
        }
        std::string message = dot != std::string::npos
            ? std::format("{} is not an active plugin: it is not installed, or MO2 has it disabled.", modName)
            : std::format("No active plugin is named exactly \"{}\" (include the extension: .esp, .esm or .esl).", modName);
        if (!matches.empty()) {
            message += " Active plugins with a similar name: ";
            for (std::size_t i = 0; i < matches.size(); ++i) message += (i ? ", " : "") + matches[i];
            if (total > matches.size()) message += std::format(" (and {} more)", total - matches.size());
            message += ".";
        }
        return {{"error", message}};
    }

    json LoadSave(const std::string& saveName) {
        auto* mgr = RE::BGSSaveLoadManager::GetSingleton();
        if (!mgr) return {{"error", "Save manager not available"}};

        // Check the file in the game's
        // save folder: <Documents>\My Games\Skyrim Special Edition\ + sLocalSavePath (default "Saves\"); MO2's local saves
        // map onto that same virtual path. When the folder itself is not found, do not block.
        try {
            if (auto logDir = SKSE::log::log_directory()) {
                std::string sub = "Saves\\";
                if (auto* ini = RE::INISettingCollection::GetSingleton()) {
                    if (auto* s = ini->GetSetting("sLocalSavePath:General"); s && s->GetString() && *s->GetString())
                        sub = s->GetString();
                }
                // the pipe sends UTF-8; build the paths from UTF-8 so a non-ASCII name is not mangled
                const auto dir = logDir->parent_path() / std::filesystem::path(reinterpret_cast<const char8_t*>(sub.c_str()));
                std::string file = saveName;
                if (file.size() < 4 || _stricmp(file.c_str() + file.size() - 4, ".ess") != 0) file += ".ess";
                const auto full = dir / std::filesystem::path(reinterpret_cast<const char8_t*>(file.c_str()));
                if (std::filesystem::is_directory(dir) && !std::filesystem::is_regular_file(full))
                    return {{"error", "No save named \"" + saveName + "\" in the game's save folder. Nothing was loaded."}};
            }
        } catch (...) {}

        mgr->Load(saveName.c_str());
        return {{"loading", true}, {"saveName", saveName}};
    }

    json LoadMostRecentSave() {
        auto* mgr = RE::BGSSaveLoadManager::GetSingleton();
        if (!mgr) return {{"error", "Save manager not available"}};

        bool success = mgr->LoadMostRecentSaveGame();
        return {{"loading", success}};
    }

    // ==================== Plugin configs through MO2's VFS ====================
    // The .NET server read <SKYRIM_PATH>\Data\SKSE\Plugins from OUTSIDE the game, where MO2's virtual Data does not
    // exist: "Plugins directory not found" / "File not found: Example.ini". This process runs under the VFS, so the
    // same relative path sees every mod's winning file (GetLoadedSKSEPlugins already relies on it).

    static bool SafeName(const std::string& n) {
        return !n.empty() && n.find("..") == std::string::npos && n.find('/') == std::string::npos &&
               n.find('\\') == std::string::npos && n.find(':') == std::string::npos;
    }

    json ReadPluginConfig(const std::string& filename) {
        if (!SafeName(filename)) return {{"error", "Invalid filename: no path separators or .."}};
        const auto p = std::filesystem::current_path() / "Data" / "SKSE" / "Plugins" / filename;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(p, ec)) return {{"error", "File not found in the game's Data (VFS): " + filename}};
        const auto size = std::filesystem::file_size(p, ec);
        if (size > 512 * 1024) return {{"error", "File over 512 KB: " + filename}};
        std::ifstream f(p, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        return {{"filename", filename}, {"sizeBytes", size}, {"content", content}};
    }

    json ListPluginConfigs(const std::string& pattern) {
        const auto dir = std::filesystem::current_path() / "Data" / "SKSE" / "Plugins";
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) return {{"error", "Data\\SKSE\\Plugins not visible from the game process"}};
        auto lower = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        };
        const std::string pat = lower(pattern == "*" ? "" : pattern);
        json files = json::array();
        for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
            if (!e.is_regular_file()) continue;
            const auto name = e.path().filename().string();
            const auto ext = lower(e.path().extension().string());
            if (ext != ".json" && ext != ".ini" && ext != ".txt" && ext != ".toml" && ext != ".yaml" && ext != ".yml") continue;
            if (!pat.empty() && lower(name).find(pat) == std::string::npos) continue;
            files.push_back({{"filename", name}, {"sizeBytes", e.file_size()}});
        }
        return {{"files", files}, {"count", files.size()}};
    }

    // The ENGINE's own answer to "does this asset exist", through the
    // VFS and every mounted BSA (RE::BSResourceNiBinaryStream, EF-09-005), for any missing-asset claim our offline
    // tools make. Paths are Data-relative ("meshes\\clutter\\x.nif").
    json AssetExists(const json& paths) {
        json out = json::array();
        if (!paths.is_array()) return {{"error", "paths must be an array of Data-relative paths"}};
        for (auto& p : paths) {
            if (!p.is_string()) continue;
            const std::string path = p.get<std::string>();
            RE::BSResourceNiBinaryStream s(path);
            out.push_back({{"path", path}, {"exists", s.good()}});
        }
        return {{"assets", out}, {"count", out.size()}};
    }

    // Idea from Mesh Reload Framework's MRF_GetLoadedModels / MRF_GetLoadedModelForms (hakasapl, GPL-3.0); this is
    // an independent implementation. "What model does the loaded game show, and which form owns it", read live.
    // Paths are spelled as the engine's model request does: lowercase, backslashes, and "meshes\" prepended unless the
    // path already starts with it (a leading "data\" in a model field is a real folder: the engine makes it
    // meshes\data\..., so it is kept). Sources, each tagged in `via`:
    //   base      a loaded, enabled reference with 3D: its ExtraModelSwap model if it has one, else its base's TESModel
    //             (an ARMO's world model; a destruction-stage replacement is NOT seen)
    //   biped     an actor's third-person biped slots with an attached clone (ARMA, or the weapon / its WNAM static)
    //   biped1st  the player's first-person biped, only while the camera is in first person
    // Not covered: art objects, effect shaders, preloads, particles, grass, LOD, facegen heads.
    // Cost: one walk of every loaded reference per call on the game thread; filter/path are applied DURING the walk.
    namespace {
        constexpr const char* kModelCoverage =
            "loaded references' model (ExtraModelSwap first, else base; ARMO world model) + actor biped slots (3rd "
            "person; the player's 1st person only in first person); NOT art objects, effect shaders, preloads, "
            "particles, grass, LOD, facegen, destruction-stage models";

        struct ModelOwner {
            RE::FormID owner;     // 0 = unresolved
            RE::FormID ref;
            const char* via;
            RE::TESForm* form;    // only for FormRow; readability checked at collection
        };

        std::string Lower(std::string p) {
            for (auto& c : p) c = (c == '/') ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return p;
        }

        // engine spelling of a TESModel field
        std::string NormModelPath(const char* raw) {
            if (!raw || !*raw) return {};
            std::string p = Lower(raw);
            while (!p.empty() && p.front() == '\\') p.erase(0, 1);
            if (p.empty()) return {};
            if (p.rfind("meshes\\", 0) != 0) p = "meshes\\" + p;
            return p;
        }

        // a path the user typed: our emitted form, or Data-relative ("data\meshes\x.nif"), or mesh-root relative
        std::string NormQueryPath(const std::string& raw) {
            std::string p = Lower(raw);
            while (!p.empty() && p.front() == '\\') p.erase(0, 1);
            if (p.rfind("data\\meshes\\", 0) == 0) p.erase(0, 5);
            if (p.empty()) return {};
            if (p.rfind("meshes\\", 0) != 0) p = "meshes\\" + p;
            return p;
        }

        RE::TESForm* Readable(RE::TESForm* f) { return (f && Helpers::FormReadable(f)) ? f : nullptr; }

        // the form whose TESModel IS the slot's part: the ARMA, the weapon, or the weapon's WNAM static
        RE::TESForm* SlotOwner(const RE::BIPOBJECT& o) {
            if (auto* a = Readable(o.addon)) return a;
            auto* item = Readable(o.item);
            if (!item) return nullptr;
            if (auto* w = item->As<RE::TESObjectWEAP>()) {
                if (o.part == static_cast<RE::TESModel*>(w)) return w;
                if (auto* st = Readable(w->firstPersonModelObject); st && o.part == static_cast<RE::TESModel*>(
                        static_cast<RE::TESObjectSTAT*>(st)))
                    return st;
                return nullptr;    // a part we cannot attribute: reported with owner 0
            }
            return item;
        }

        using Sink = std::function<void(std::string&&, const ModelOwner&)>;

        void AddBiped(const Sink& sink, RE::TESObjectREFR* ref, const RE::BSTSmartPointer<RE::BipedAnim>& biped,
                      const char* via) {
            if (!biped) return;
            for (auto& o : biped->objects) {
                if (!o.partClone || !o.part || !o.partClone->parent) continue;   // detached clone: not in the scene
                auto p = NormModelPath(o.part->GetModel());
                if (p.empty()) continue;
                auto* owner = SlotOwner(o);
                sink(std::move(p), {owner ? owner->GetFormID() : 0, ref->GetFormID(), via, owner});
            }
        }

        void WalkLoadedModels(const Sink& sink) {
            auto* tes = RE::TES::GetSingleton();
            if (!tes) return;
            auto* cam = RE::PlayerCamera::GetSingleton();
            const bool firstPerson = cam && cam->IsInFirstPerson();
            // TES::ForEachReference also walks the worldspace's persistent cell, which holds nothing on screen.
            // Models on screen only live in ATTACHED loaded cells, so walk exactly those: the interior cell, or the grid.
            std::function<RE::BSContainer::ForEachResult(RE::TESObjectREFR*)> perRef;
            auto visitCell = [&](RE::TESObjectCELL* cell) {
                if (cell && Helpers::FormReadable(cell) && cell->IsAttached()) cell->ForEachReference(perRef);
            };
            perRef = [&](RE::TESObjectREFR* ref) -> RE::BSContainer::ForEachResult {
                if (!ref || !Helpers::FormReadable(ref) || ref->IsDisabled() || !ref->Get3D())
                    return RE::BSContainer::ForEachResult::kContinue;
                auto* base = Readable(ref->GetBaseObject());
                const char* raw = nullptr;
                RE::TESForm* owner = base;
                if (auto* swap = ref->extraList.GetByType<RE::ExtraModelSwap>(); swap && swap->modelSwap) {
                    raw = swap->modelSwap->GetModel();
                    if (auto* sf = Readable(swap->modelSwapForm)) owner = sf;
                } else if (base) {
                    if (auto* armo = base->As<RE::TESObjectARMO>()) {
                        raw = armo->worldModels[RE::SEXES::kMale].GetModel();
                        if (!raw || !*raw) raw = armo->worldModels[RE::SEXES::kFemale].GetModel();
                    } else if (auto* m = base->As<RE::TESModel>()) {
                        raw = m->GetModel();
                    }
                }
                if (auto p = NormModelPath(raw); !p.empty())
                    sink(std::move(p), {owner ? owner->GetFormID() : 0, ref->GetFormID(), "base", owner});
                if (ref->GetFormType() == RE::FormType::ActorCharacter) {
                    AddBiped(sink, ref, ref->GetBiped(false), "biped");
                    if (ref->IsPlayerRef() && firstPerson) AddBiped(sink, ref, ref->GetBiped(true), "biped1st");
                }
                return RE::BSContainer::ForEachResult::kContinue;
            };
            // keep the old walk's coverage: the current interior whatever its attached bit, the attached grid
            // cells, and the worldspace sky cell (CommonLib's TES::ForEachReference adds it too)
            if (auto* in = tes->interiorCell; in && Helpers::FormReadable(in)) {
                in->ForEachReference(perRef);
            } else if (auto* grid = tes->gridCells) {
                for (std::uint32_t x = 0; x < grid->length; ++x)
                    for (std::uint32_t y = 0; y < grid->length; ++y) visitCell(grid->GetCell(x, y));
            }
            if (auto* ws = tes->worldSpace; ws && Helpers::FormReadable(ws)) {
                if (auto* sky = ws->GetSkyCell(); sky && Helpers::FormReadable(sky)) sky->ForEachReference(perRef);
            }
        }

        json FormRow(RE::TESForm* f) {
            if (!Readable(f)) return nullptr;
            char name[256];
            Helpers::SafeFormName(f, name, sizeof(name));
            auto* file = f->GetFile(0);
            return {{"formId", std::format("{:08X}", f->GetFormID())},
                    {"type", std::string(RE::FormTypeToString(f->GetFormType()))},
                    {"editorId", std::string(f->GetFormEditorID() ? f->GetFormEditorID() : "")},
                    {"name", std::string(name)},
                    {"plugin", file ? std::string(file->GetFilename()) : std::string()}};
        }
    }

    json GetLoadedModels(const std::string& filter, int limit) {
        const std::string f = Lower(filter);
        std::unordered_map<std::string, std::size_t> shown;
        std::size_t distinct = 0;
        std::unordered_set<std::string> all;
        WalkLoadedModels([&](std::string&& p, const ModelOwner&) {
            if (all.insert(p).second) ++distinct;
            if (f.empty() || p.find(f) != std::string::npos) ++shown[p];
        });
        std::vector<std::string> keys;
        keys.reserve(shown.size());
        for (auto& [k, _] : shown) keys.push_back(k);
        std::sort(keys.begin(), keys.end());
        json rows = json::array();
        for (auto& k : keys) {
            if (limit > 0 && rows.size() >= static_cast<std::size_t>(limit)) break;
            rows.push_back({{"path", k}, {"shownBy", shown[k]}});
        }
        return {{"models", rows}, {"matched", keys.size()}, {"distinctLoaded", distinct},
                {"truncated", limit > 0 && keys.size() > static_cast<std::size_t>(limit)}, {"covers", kModelCoverage}};
    }

    json GetLoadedModelForms(const std::string& path, int limit) {
        const auto key = NormQueryPath(path);
        if (key.empty()) return {{"error", "path is empty"}};
        std::unordered_set<RE::FormID> seen;
        json forms = json::array();
        json refs = json::array();
        std::size_t shownBy = 0, unresolved = 0;
        WalkLoadedModels([&](std::string&& p, const ModelOwner& o) {
            if (p != key) return;
            ++shownBy;
            if (!o.owner) ++unresolved;
            if (o.owner && seen.insert(o.owner).second) {
                auto row = FormRow(o.form);
                if (!row.is_null()) forms.push_back(row);
            }
            if (limit <= 0 || refs.size() < static_cast<std::size_t>(limit))
                refs.push_back({{"ref", std::format("{:08X}", o.ref)}, {"via", o.via},
                                {"owner", o.owner ? std::format("{:08X}", o.owner) : std::string("unresolved")}});
        });
        return {{"path", key}, {"forms", forms}, {"shownBy", shownBy}, {"unresolvedOwners", unresolved},
                {"refs", refs}, {"refsTruncated", limit > 0 && shownBy > static_cast<std::size_t>(limit)},
                {"covers", kModelCoverage}};
    }

    static constexpr RE::FormID kMasterCategory = 0x000EB803;   // Skyrim.esm AudioCategoryMaster

    // Getters for what the toggles / set_volume change, so a probe can restore exactly.
    json GetToggleState() {
        json r;
        REL::Relocation<bool*> godMode{ RELOCATION_ID(517711, 404238) };
        r["godMode"] = *godMode;
        r["immortalMode"] = nullptr;
        r["immortalNote"] = "console tim state has no known getter; toggle_immortal_mode reports what tim printed";
        r["collisionTracked"] = WorldManager::GetTrackedCollision();
        // An INI preference (what the options menu saves), not a game setting; the live value is the master category's.
        auto* prefs = RE::INIPrefSettingCollection::GetSingleton();
        auto* vol = prefs ? prefs->GetSetting("fAudioMasterVolume:AudioMenu") : nullptr;
        r["fAudioMasterVolume"] = vol ? json(vol->GetFloat()) : json(nullptr);
        auto* master = RE::TESForm::LookupByID<RE::BGSSoundCategory>(kMasterCategory);
        r["masterVolume"] = master ? json(master->GetCategoryVolume()) : json(nullptr);
        return r;
    }

    // The master category itself, until the options menu or a restart sets it again; the player's saved preference stays.
    json SetMasterVolume(float volume) {
        if (!(volume >= 0.0f && volume <= 1.0f)) return {{"error", "volume is 0.0 to 1.0"}};
        auto* master = RE::TESForm::LookupByID<RE::BGSSoundCategory>(kMasterCategory);
        if (!master) return {{"error", "No master sound category (AudioCategoryMaster)"}};
        const float before = master->GetCategoryVolume();
        master->SetCategoryVolume(volume);
        return {{"before", before}, {"masterVolume", master->GetCategoryVolume()},
                {"note", "for this launch; the saved preference is unchanged"}};
    }

    // from SkyLink upstream v1.7.0 UtilityManager (MIT, jarvann/SkryimMCM; their FEAT-278).
    json GetSessionState() {
        auto* ui = RE::UI::GetSingleton();
        auto* player = RE::PlayerCharacter::GetSingleton();
        const bool mainMenu = ui && ui->IsMenuOpen(RE::MainMenu::MENU_NAME);
        const bool inGame = player && player->GetParentCell() != nullptr;
        return {{"mainMenuOpen", mainMenu}, {"gameLoaded", inGame},
                {"loadingMenuOpen", ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)}};
    }

    // Quit the way Quit to Desktop does (the main loop sees the flag and shuts down cleanly), not qqq's hard exit.
    json QuitGame() {
        auto* main = RE::Main::GetSingleton();
        if (!main) return {{"error", "Main not available"}};
        TextureReload::Revert({});   // previews hold a texture each: the engine's own go back before it tears down
        main->quitGame = true;
        return {{"quitting", true}};
    }

}
