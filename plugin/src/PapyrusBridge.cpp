#include "PapyrusBridge.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <regex>
#include <future>
#include <format>
#include <cstring>
#include <memory>

namespace Conduit::PapyrusBridge {
    static std::atomic<int> g_liveCallbacks{0};
    int LiveCallbacks() { return g_liveCallbacks.load(); }

    using json = nlohmann::json;

    // ==================== Catalog Cache ====================

    static std::mutex s_catalogMutex;
    static json s_catalog;
    static bool s_catalogLoaded = false;

    static std::string GetCatalogPath() {
        auto skyrimPath = std::filesystem::current_path();
        return (skyrimPath / "Data" / "SKSE" / "Plugins" / "Vahlok_Conduit_PapyrusCatalog.json").string();
    }

    // ==================== PSC Scanner ====================

    struct ParsedFunction {
        std::string name;
        std::string returnType;
        std::vector<std::pair<std::string, std::string>> params;  // type, name
        bool isGlobal = false;
    };

    static std::vector<ParsedFunction> ParseNativeFunctions(const std::string& content) {
        std::vector<ParsedFunction> functions;

        // Match: [ReturnType] function FuncName(params) [global] native
        std::regex funcRegex(
            R"(^\s*(?:(\w+)\s+)?function\s+(\w+)\s*\(([^)]*)\)\s*(.*?native.*?)$)",
            std::regex::icase);

        std::regex paramRegex(R"((\w+)\s+(\w+))");

        auto begin = std::sregex_iterator(content.begin(), content.end(), funcRegex);
        auto end = std::sregex_iterator();

        for (auto it = begin; it != end; ++it) {
            auto& match = *it;
            std::string modifiers = match[4].str();

            // Only native functions
            std::string lowerMod = modifiers;
            std::transform(lowerMod.begin(), lowerMod.end(), lowerMod.begin(), ::tolower);
            if (lowerMod.find("native") == std::string::npos) continue;

            ParsedFunction func;
            func.returnType = match[1].matched ? match[1].str() : "void";
            func.name = match[2].str();
            func.isGlobal = lowerMod.find("global") != std::string::npos;

            // Parse parameters
            std::string paramStr = match[3].str();
            auto pBegin = std::sregex_iterator(paramStr.begin(), paramStr.end(), paramRegex);
            auto pEnd = std::sregex_iterator();
            for (auto pit = pBegin; pit != pEnd; ++pit) {
                func.params.push_back({(*pit)[1].str(), (*pit)[2].str()});
            }

            functions.push_back(func);
        }

        return functions;
    }

    json ScanPapyrusSources() {
        auto skyrimPath = std::filesystem::current_path();
        auto sourceDir = skyrimPath / "Data" / "Scripts" / "Source";

        if (!std::filesystem::exists(sourceDir)) {
            return {{"error", "Scripts/Source directory not found"}};
        }

        json catalog;
        catalog["version"] = 1;
        catalog["source"] = "runtime_psc_scan";
        int totalScripts = 0;
        int totalFunctions = 0;

        json scripts = json::object();

        for (auto& entry : std::filesystem::directory_iterator(sourceDir)) {
            if (!entry.is_regular_file()) continue;
            if (entry.path().extension() != ".psc") continue;

            try {
                std::ifstream file(entry.path());
                if (!file.is_open()) continue;

                std::string content((std::istreambuf_iterator<char>(file)),
                                     std::istreambuf_iterator<char>());
                file.close();

                auto functions = ParseNativeFunctions(content);
                if (functions.empty()) continue;

                // Get script name from scriptName declaration or filename
                std::string scriptName = entry.path().stem().string();
                std::regex scriptNameRegex(R"(^\s*scriptName\s+(\w+))", std::regex::icase);
                std::smatch snMatch;
                if (std::regex_search(content, snMatch, scriptNameRegex)) {
                    scriptName = snMatch[1].str();
                }

                json scriptJson;
                scriptJson["sourceFile"] = entry.path().filename().string();
                scriptJson["functionCount"] = functions.size();

                json funcArray = json::array();
                for (auto& func : functions) {
                    json f;
                    f["name"] = func.name;
                    f["returnType"] = func.returnType;
                    f["isGlobal"] = func.isGlobal;

                    json params = json::array();
                    for (auto& [type, name] : func.params) {
                        params.push_back({{"type", type}, {"name", name}});
                    }
                    f["params"] = params;
                    funcArray.push_back(f);
                }
                scriptJson["functions"] = funcArray;

                scripts[scriptName] = scriptJson;
                totalScripts++;
                totalFunctions += functions.size();

            } catch (...) {
                continue;
            }
        }

        catalog["totalScripts"] = totalScripts;
        catalog["totalFunctions"] = totalFunctions;
        catalog["scripts"] = scripts;

        // Write to cache file
        try {
            std::ofstream outFile(GetCatalogPath());
            if (outFile.is_open()) {
                outFile << catalog.dump(2);
                outFile.close();
                SKSE::log::info("Papyrus catalog written: {} scripts, {} functions",
                    totalScripts, totalFunctions);
            }
        } catch (...) {
            SKSE::log::error("Failed to write Papyrus catalog file");
        }

        return catalog;
    }

    json GetPapyrusCatalog() {
        std::lock_guard lock(s_catalogMutex);

        if (s_catalogLoaded) {
            return s_catalog;
        }

        // Try loading cached catalog
        try {
            std::ifstream file(GetCatalogPath());
            if (file.is_open()) {
                s_catalog = json::parse(file);
                s_catalogLoaded = true;
                SKSE::log::info("Papyrus catalog loaded from cache: {} scripts",
                    s_catalog.value("totalScripts", 0));
                return s_catalog;
            }
        } catch (...) {}

        // No cache — scan now
        SKSE::log::info("No Papyrus catalog cache found, scanning...");
        s_catalog = ScanPapyrusSources();
        s_catalogLoaded = true;
        return s_catalog;
    }

    json GetScriptFunctions(const std::string& className) {
        auto catalog = GetPapyrusCatalog();
        auto& scripts = catalog["scripts"];

        if (scripts.contains(className)) {
            return scripts[className];
        }

        // Case-insensitive search
        std::string lowerName = className;
        std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(), ::tolower);

        for (auto& [name, data] : scripts.items()) {
            std::string lowerScript = name;
            std::transform(lowerScript.begin(), lowerScript.end(), lowerScript.begin(), ::tolower);
            if (lowerScript == lowerName) {
                return data;
            }
        }

        return {{"error", "Script class not found: " + className}};
    }

    json GetScriptsOnRef(const std::string& refFormIdHex) {
        RE::FormID formId = 0;
        try {
            if (refFormIdHex.empty() || refFormIdHex == "player") {
                formId = 0x14u;
            } else {
                std::size_t idx = 0;
                unsigned long val = std::stoul(refFormIdHex, &idx, 16);
                if (idx != refFormIdHex.size())
                    throw std::invalid_argument("trailing chars");
                formId = static_cast<RE::FormID>(val);
            }
        } catch (...) {
            return {{"error", "Invalid refId: " + refFormIdHex}};
        }

        auto* form = RE::TESForm::LookupByID(formId);
        if (!form) {
            return {{"error", "Form not found: " + refFormIdHex}};
        }

        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!vm) {
            return {{"error", "Papyrus VM not available"}};
        }

        auto* policy = vm->handlePolicy;
        if (!policy) {
            return {{"error", "VM handle policy not available"}};
        }

        RE::VMHandle handle = policy->GetHandleForObject(form->GetFormType(), form);
        if (handle == policy->EmptyHandle()) {
            return {
                {"refId", refFormIdHex},
                {"scripts", json::array()},
                {"count", 0}
            };
        }

        json scripts = json::array();
        {
            RE::BSSpinLockGuard lock{vm->attachedScriptsLock};
            auto it = vm->attachedScripts.find(handle);
            if (it != vm->attachedScripts.end()) {
                for (auto& attachedScript : it->second) {
                    auto* obj = attachedScript.get();
                    if (obj) {
                        auto* typeInfo = obj->GetTypeInfo();
                        if (typeInfo) {
                            const char* name = typeInfo->GetName();
                            if (name && name[0] != '\0') {
                                scripts.push_back(std::string(name));
                            }
                        }
                    }
                }
            }
        }

        return {
            {"refId", refFormIdHex},
            {"scripts", scripts},
            {"count", scripts.size()}
        };
    }

    // ==================== Pending timers / VM registrations ====================
    // READ-ONLY. SkyrimVM keeps every RegisterForUpdate / RegisterForSingleUpdate(GameTime) as an
    // UpdateDataEvent in two lock-guarded arrays, keyed by VM handle. A script whose update chain died has
    // NO entry here -- which is the observation that "stuck quest / dead framework" diagnosis has lacked.
    // Handles: for a form, low 32 bits = FormID (quest aliases etc. use other handle types; they appear in
    // "all" mode with formId = low 32 bits and whatever LookupByID finds, or null).
    namespace {
        json describeHandle(RE::VMHandle h) {
            char buf[20];
            std::snprintf(buf, sizeof(buf), "%016llX", static_cast<unsigned long long>(h));
            const auto fid = static_cast<RE::FormID>(h & 0xFFFFFFFFull);
            char fbuf[12];
            std::snprintf(fbuf, sizeof(fbuf), "%08X", fid);
            // The low 32 bits are the FormID ONLY for a form-owned handle; alias and active-effect handles use
            // other layouts, so the lookup below is labelled a GUESS unless the handle type is the form's own
            // (unverified layout, so the label is deliberate).
            const auto htype = static_cast<std::uint32_t>(h >> 32);
            json j = {{"handle", buf}, {"formId_low32", fbuf}, {"handleType", htype}};
            if (auto* f = RE::TESForm::LookupByID(fid)) {
                const char* name = f->GetName();
                const char* edid = f->GetFormEditorID();
                const bool own = htype == static_cast<std::uint32_t>(f->GetFormType());
                j["owner_confidence"] = own ? "form handle (type matches)" : "GUESS (handle type != form type)";
                j["formType"] = RE::FormTypeToString(f->GetFormType());
                if (name && name[0]) j["name"] = name;
                if (edid && edid[0]) j["editorId"] = edid;
            }
            return j;
        }

        // Primitive copy taken UNDER the queue lock; everything else (form lookup, names, JSON) happens after
        // release, because the game thread needs these locks to schedule and fire events.
        struct UpdateSnap {
            RE::VMHandle handle;
            bool repeat;
            bool gameTime;
            std::uint32_t updateTime;
            std::uint32_t timeToSendEvent;
        };
        struct LosSnap {
            RE::VMHandle handle;
            RE::FormID viewer;
            RE::FormID target;
            int type;
        };
        constexpr std::size_t kMaxAllRows = 500;

        json describeUpdate(const UpdateSnap& e, std::uint32_t now) {
            json j = describeHandle(e.handle);
            j["clock"] = e.gameTime ? "game" : "real";
            j["kind"] = e.repeat ? "repeat" : "single";
            j["updateTime_raw"] = e.updateTime;
            j["timeToSendEvent_raw"] = e.timeToSendEvent;
            // Modular: both are uint32 clocks that wrap (~49.7 days of real ms); valid while the interval is
            // under half the clock range.
            const auto remaining = static_cast<std::int64_t>(static_cast<std::int32_t>(e.timeToSendEvent - now));
            const bool gameTime = e.gameTime;
            j["remaining_raw"] = remaining;
            // Derived, labelled as such: real clock is milliseconds; game clock is days x 1000 (SkyrimVM.h).
            if (gameTime) {
                j["interval_game_hours_derived"] = e.updateTime / 1000.0 * 24.0;
                j["remaining_game_hours_derived"] = remaining / 1000.0 * 24.0;
            } else {
                j["interval_seconds_derived"] = e.updateTime / 1000.0;
                j["remaining_seconds_derived"] = remaining / 1000.0;
            }
            return j;
        }
    }

    static json GetScriptTimersImpl(const std::string& refFormIdHex);

    // Every response, including the early returns, carries the provisional-runtime warning.
    json GetScriptTimers(const std::string& refFormIdHex) {
        json out = GetScriptTimersImpl(refFormIdHex);
        if (out.is_object()) {
            out["unverified"] = "SkyrimVM member offsets come from CommonLibSSE-NG's reverse-engineered header and "
                                "are NOT yet validated on AE 1.6.1170; *_derived units come from its comments (real "
                                "deadlines vs currentVMMenuModeTime, game deadlines vs currentVMDaysPassed x1000). "
                                "Treat every value as provisional until checked on your runtime.";
        }
        return out;
    }

    static json GetScriptTimersImpl(const std::string& refFormIdHex) {
        auto* svm = RE::SkyrimVM::GetSingleton();
        if (!svm) {
            return {{"error", "SkyrimVM not available"}};
        }
        const bool all = refFormIdHex == "all";
        RE::VMHandle want = 0;
        if (!all) {
            RE::FormID formId = 0;
            try {
                if (refFormIdHex.empty() || refFormIdHex == "player") {
                    formId = 0x14u;
                } else {
                    std::size_t idx = 0;
                    unsigned long val = std::stoul(refFormIdHex, &idx, 16);
                    if (idx != refFormIdHex.size())
                        throw std::invalid_argument("trailing chars");
                    formId = static_cast<RE::FormID>(val);
                }
            } catch (...) {
                return {{"error", "Invalid refId: " + refFormIdHex}};
            }
            auto* form = RE::TESForm::LookupByID(formId);
            if (!form) {
                return {{"error", "Form not found: " + refFormIdHex}};
            }
            auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
            if (!vm || !vm->handlePolicy) {
                return {{"error", "Papyrus VM not available"}};
            }
            want = vm->handlePolicy->GetHandleForObject(form->GetFormType(), form);
            if (want == vm->handlePolicy->EmptyHandle()) {
                return {{"refId", refFormIdHex}, {"bound", false},
                        {"note", "no VM handle: nothing script-side is bound to this form, so it cannot hold a timer"}};
            }
        }

        std::uint32_t nowReal = 0, nowGame = 0, nowMenu = 0;
        {
            RE::BSSpinLockGuard lock{svm->currentVMTimeLock};
            nowReal = svm->currentVMTime;
            nowGame = svm->currentVMDaysPassed;
            nowMenu = svm->currentVMMenuModeTime;  // header: real deadlines = updateTime + this clock
        }
        std::vector<UpdateSnap> usnap;
        usnap.reserve(kMaxAllRows);  // allocate BEFORE taking any queue lock
        std::vector<LosSnap> lsnap;
        lsnap.reserve(kMaxAllRows);
        std::size_t totalReal = 0, totalGame = 0;
        bool truncated = false;
        {
            RE::BSSpinLockGuard lock{svm->queuedOnUpdateEventLock};
            totalReal = svm->queuedOnUpdateEvents.size();
            totalGame = svm->queuedOnUpdateGameEvents.size();
            auto take = [&](auto& arr, bool game) {
                for (auto& p : arr) {
                    if (!p || !(all || p->handle == want)) continue;
                    if (usnap.size() >= kMaxAllRows) { truncated = true; return; }
                    usnap.push_back({p->handle, p->updateType == RE::SkyrimVM::UpdateDataEvent::UpdateType::kRepeat,
                                     game, p->updateTime, p->timeToSendEvent});
                }
            };
            take(svm->queuedOnUpdateEvents, false);
            take(svm->queuedOnUpdateGameEvents, true);
        }
        {
            RE::BSSpinLockGuard lock{svm->queuedLOSEventCheckLock};
            for (auto& p : svm->queuedLOSEventChecks) {
                if (!p || !(all || p->handle == want)) continue;
                if (usnap.size() + lsnap.size() >= kMaxAllRows) { truncated = true; break; }  // ONE shared cap
                lsnap.push_back({p->handle, p->akViewerFormID, p->akTargetFormID, static_cast<int>(p->losEventType)});
            }
        }
        // Locks released: now resolve and serialise.
        json updates = json::array();
        for (auto& e : usnap) updates.push_back(describeUpdate(e, e.gameTime ? nowGame : nowMenu));
        json los = json::array();
        for (auto& e : lsnap) {
            json j = describeHandle(e.handle);
            char v[12], t[12];
            std::snprintf(v, sizeof(v), "%08X", e.viewer);
            std::snprintf(t, sizeof(t), "%08X", e.target);
            j["viewer"] = v;
            j["target"] = t;
            j["event"] = e.type == 0 ? "gain" : e.type == 1 ? "lost" : "both";
            los.push_back(j);
        }
        json out = {
            {"refId", all ? "all" : refFormIdHex},
            {"updates", updates},
            {"lineOfSight", los},
            {"truncated_at", truncated ? json(kMaxAllRows) : json(nullptr)},
            {"queue_totals", {{"onUpdate", totalReal}, {"onUpdateGameTime", totalGame}}},
            {"vm_clock", {{"currentVMTime_ms", nowReal}, {"currentVMMenuModeTime_ms", nowMenu}, {"currentVMDaysPassed_x1000", nowGame}}},
        };
        // Primitives only under each lock; JSON after release.
        std::size_t w1 = 0, w2 = 0, w3 = 0;
        {
            RE::BSSpinLockGuard lock{svm->queuedWaitEventLock};
            w1 = svm->queuedWaitCalls.size();
            w2 = svm->queuedWaitMenuModeCalls.size();
            w3 = svm->queuedWaitGameCalls.size();
        }
        out["pending_waits"] = {{"wait", w1}, {"waitMenuMode", w2}, {"waitGameTime", w3}};
        if (!all) {
            bool sleep = false, stats = false, inv = false;
            {
                RE::BSSpinLockGuard lock{svm->registeredSleepEventsLock};
                sleep = svm->registeredSleepEvents.contains(want);
            }
            {
                RE::BSSpinLockGuard lock{svm->registeredStatsEventsLock};
                stats = svm->registeredStatsEvents.contains(want);
            }
            {
                RE::BSSpinLockGuard lock{svm->InventoryEventFilterMapLock};
                inv = svm->InventoryEventFilterMap.contains(want);
            }
            out["handle"] = describeHandle(want)["handle"];
            out["registeredForSleep"] = sleep;
            out["registeredForTrackedStats"] = stats;
            out["hasInventoryEventFilter"] = inv;
        }
        out["not_covered"] = "SKSE registrations (RegisterForKey/Menu/ModEvent/CameraState/ControlDown...) live in "
                             "SKSE's own RegistrationSets, and animation events on the actor's graph; neither is "
                             "in SkyrimVM, so their absence here proves nothing.";
        return out;
    }

    // ==================== VM Call Bridge ====================

    // Custom callback functor that stores the result and signals a promise
    class PapyrusCallback : public RE::BSScript::IStackCallbackFunctor {
    public:
        std::promise<json> promise;
        // Resolve the promise at most once. The VM holds its own refcounted
        // pointer to this callback (passed by ref to DispatchStaticCall), so a
        // late/duplicate invocation can fire after CallPapyrusFunction has already
        // returned on timeout — set_value() on an already-satisfied or reader-gone
        // promise would otherwise throw std::future_error and escape.
        std::atomic<bool> resolved{false};

        // the VM holds this functor (code in the logic DLL) until the call returns, so the DLL may unload
        // only when none is alive.
        PapyrusCallback() { g_liveCallbacks.fetch_add(1); }
        ~PapyrusCallback() override { g_liveCallbacks.fetch_sub(1); }

        void operator()(RE::BSScript::Variable a_result) override {
            if (resolved.exchange(true)) return;  // duplicate callback — ignore
            try {
                json result;
                auto rawType = a_result.GetType().GetRawType();

                if (rawType == RE::BSScript::TypeInfo::RawType::kNone) {
                    result = nullptr;
                } else if (rawType == RE::BSScript::TypeInfo::RawType::kString) {
                    result = std::string(a_result.GetString());
                } else if (rawType == RE::BSScript::TypeInfo::RawType::kInt) {
                    result = a_result.GetSInt();
                } else if (rawType == RE::BSScript::TypeInfo::RawType::kFloat) {
                    result = a_result.GetFloat();
                } else if (rawType == RE::BSScript::TypeInfo::RawType::kBool) {
                    result = a_result.GetBool();
                } else {
                    result = "complex_type";
                }

                promise.set_value({{"result", result}});
            } catch (...) {
                try { promise.set_value({{"error", "Failed to unpack result"}}); } catch (...) {}
            }
        }

        void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}
    };

    // ==================== Pre-dispatch validation (upstream 412dea3) ====================

    static std::string TypeName(const RE::BSScript::TypeInfo& a_type) {
        using RawType = RE::BSScript::TypeInfo::RawType;
        if (a_type.IsArray()) return "Array";
        if (a_type.IsObject()) {
            auto* info = a_type.GetTypeInfo();
            return info && info->GetName() ? info->GetName() : "Object";
        }
        switch (a_type.GetRawType()) {
        case RawType::kNone:   return "None";
        case RawType::kString: return "String";
        case RawType::kInt:    return "Int";
        case RawType::kFloat:  return "Float";
        case RawType::kBool:   return "Bool";
        default:               return "Unknown";
        }
    }

    static std::string Signature(const std::string& a_className, RE::BSScript::IFunction* a_func) {
        std::string sig = TypeName(a_func->GetReturnType()) + " " + a_className + "." + a_func->GetName().c_str() + "(";
        for (std::uint32_t i = 0; i < a_func->GetParamCount(); i++) {
            RE::BSFixedString name;
            RE::BSScript::TypeInfo type;
            a_func->GetParam(i, name, type);
            if (i > 0) sig += ", ";
            sig += TypeName(type) + " " + (name.c_str() ? name.c_str() : "?");
        }
        return sig + ")";
    }

    static bool NameEquals(const char* a_name, const std::string& a_wanted) {
        return a_name && _stricmp(a_name, a_wanted.c_str()) == 0;
    }

    static RE::BSScript::IFunction* FindGlobalFunction(RE::BSScript::ObjectTypeInfo* a_type, const std::string& a_fn) {
        auto* funcs = a_type->GetGlobalFuncIter();
        for (std::uint32_t i = 0; funcs && i < a_type->GetNumGlobalFuncs(); i++) {
            auto* func = funcs[i].func.get();
            if (func && NameEquals(func->GetName().c_str(), a_fn)) return func;
        }
        return nullptr;
    }

    // Member functions are inherited: walk the parent chain (Actor.PathToReference is declared on Actor, but
    // ObjectReference.Disable is reached from an Actor-typed className too).
    static RE::BSScript::IFunction* FindMemberFunction(RE::BSScript::ObjectTypeInfo* a_type, const std::string& a_fn) {
        for (auto* type = a_type; type; type = type->GetParent()) {
            auto* funcs = type->GetMemberFuncIter();
            for (std::uint32_t i = 0; funcs && i < type->GetNumMemberFuncs(); i++) {
                auto* func = funcs[i].func.get();
                if (func && NameEquals(func->GetName().c_str(), a_fn)) return func;
            }
        }
        return nullptr;
    }

    static std::string PackedTypeName(const RE::BSScript::Variable& a_v) {
        return TypeName(a_v.GetType());
    }

    // A packed form fits an Object parameter when the declared script type is the packed type or one of its parents
    // (an Actor fits ObjectReference and Form; a plain Form does not fit Quest).
    static bool PackedTypeFits(const RE::BSScript::Variable& a_v, const RE::BSScript::TypeInfo& a_param) {
        auto* want = a_param.GetTypeInfo();
        if (!want || !want->GetName()) return true;   // an untyped Object parameter takes any form
        auto vt = a_v.GetType();
        for (auto* t = vt.IsObject() ? vt.GetTypeInfo() : nullptr; t; t = t->GetParent()) {
            if (t == want || NameEquals(t->GetName(), want->GetName())) return true;
        }
        return false;
    }

    json CallPapyrusFunction(const std::string& className,
                              const std::string& functionName,
                              const json& args) {
        auto* vm = RE::SkyrimVM::GetSingleton();
        if (!vm || !vm->impl) {
            return {{"error", "Papyrus VM not available"}};
        }

        // Build function arguments from JSON array
        // Uses a custom IFunctionArguments that packs Variables at runtime
        class DynamicArgs : public RE::BSScript::IFunctionArguments {
        public:
            std::vector<RE::BSScript::Variable> vars;

            bool operator()(RE::BSScrapArray<RE::BSScript::Variable>& a_dst) const override {
                a_dst.resize(vars.size());
                for (size_t i = 0; i < vars.size(); i++) {
                    a_dst[i] = vars[i];
                }
                return true;
            }
        };

        // OWNERSHIP: the Skyrim VM takes ownership of the IFunctionArguments* and
        // frees it — this is CommonLibSSE's own contract (RE::MakeFunctionArguments
        // returns a raw `new` pointer that SendEvent/DispatchStaticCall consume and
        // delete; it is never freed by the caller). So this raw `new` is correct and
        // is NOT a leak. Do NOT wrap it in a unique_ptr / delete it here — that is a
        // double-free (per the CommonLibSSE-NG headers; this
        // reverses the earlier "dynArgs leaks" audit finding, which was wrong).
        //
        // ⛔ SUPERSEDED: the paragraph above does not describe this code: the provider stays in the
        // unique_ptr and is freed when this function returns.
        //
        // Form arguments and member calls. An argument written as
        // {"form":"<hex FormID>"} is resolved and packed as the most derived script type the form has (Actor,
        // ObjectReference, else Form), so a function taking an ObjectReference accepts it. args may also be an object
        // {"self":"<hex>","args":[...]}: the call then goes to that form's script object (DispatchMethodCall), e.g.
        // ObjectReference.Disable on a ref.
        // the envelope is validated before anything is allocated (a numeric "self" used to throw after
        // the `new`, leaking it).
        std::string selfHex;
        json argList = args;
        // {"noWait":true} returns as soon as the call is dispatched. For LATENT functions
        // (Actor.PathToReference, Utility.Wait, ...) that would otherwise time out after 5 s while the call keeps
        // running; the caller then polls state (get_ref_state) instead. The callback object outlives this function
        // through the VM's smart pointer, so a late result is dropped safely.
        const bool noWait = args.is_object() && args.value("noWait", false);
        if (args.is_object()) {
            if (args.contains("self") && !args["self"].is_string())
                return {{"error", "\"self\" must be a hex FormID string"}};
            if (args.contains("args") && !args["args"].is_array())
                return {{"error", "\"args\" must be a JSON array"}};
            selfHex = args.value("self", "");
            // an explicit empty self used to fall through to a static call
            if (args.contains("self") && selfHex.empty())
                return {{"error", "\"self\" is empty; omit it for a static call"}};
            argList = args.contains("args") ? args["args"] : json::array();
        }
        // the vendored TESForm::LookupByID copies the map lock instead of taking it; this pipe-thread path
        // takes the real read lock for the lookup
        auto lockedLookup = [](RE::FormID id) -> RE::TESForm* {
            const auto& [map, lock] = RE::TESForm::GetAllForms();
            RE::BSReadLockGuard guard{ lock };
            if (!map) return nullptr;
            auto it = map->find(id);
            return it != map->end() ? it->second : nullptr;
        };
        // packing a non-reference form as plain Form made the new type check refuse Quest / Spell / Faction
        // Keyword / Perk / MagicEffect / Shout / FormList parameters the engine's native marshallers accepted. Pack
        // every form as its OWN script type (its form type is the VM type id, as CommonLib's typed Pack does for
        // TESQuest*, SpellItem*, ...): an Actor still packs as Actor, a ref as ObjectReference.
        auto packForm = [](RE::BSScript::Variable& v, RE::TESForm* f) {
            if (auto* a = f->As<RE::Actor>()) v.Pack(a);
            else if (auto* r = f->As<RE::TESObjectREFR>()) v.Pack(r);
            else RE::BSScript::PackHandle(&v, f, static_cast<RE::VMTypeID>(f->GetFormType()));
        };
        if (!argList.is_array()) {
            return {{"error", "args must be a JSON array, e.g. [\"text\", 5, true, {\"form\":\"14\"}]"}};
        }

        // ported from SkyLink upstream 412dea3 (v1.2.1, their BUG-017): DispatchStaticCall does NOT
        // fail cleanly when the function is missing or the arguments do not match; calling a function the installed
        // script lacks crashed the game. Every call is now checked against the VM's own type info first. Adapted to
        // Conduit: member calls ("self") and Form arguments stay supported (upstream rejects both), so a member call
        // is resolved through the parent chain and a Form argument must be an instance of the declared script type.
        RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> typeInfo;
        if (!vm->impl->GetScriptObjectType1(RE::BSFixedString(className), typeInfo) || !typeInfo) {
            return {{"error", "Script class not found: " + className +
                              ". Check the spelling, or that the mod providing it is installed."}};
        }
        RE::BSScript::IFunction* func = selfHex.empty() ? FindGlobalFunction(typeInfo.get(), functionName)
                                                        : FindMemberFunction(typeInfo.get(), functionName);
        if (!func) {
            if (selfHex.empty() && FindMemberFunction(typeInfo.get(), functionName)) {
                return {{"error", functionName + " is a member function of " + className +
                                  "; pass {\"self\":\"<hex FormID>\",\"args\":[...]} to call it on a form."}};
            }
            if (!selfHex.empty() && FindGlobalFunction(typeInfo.get(), functionName)) {
                return {{"error", functionName + " is a global function of " + className + "; omit \"self\"."}};
            }
            return {{"error", "Function not found: " + className + "." + functionName +
                              ". The installed version of this script has no such function (parents included). "
                              "Use get_script_functions to list what it has."}};
        }
        const auto signature = Signature(className, func);
        const auto paramCount = func->GetParamCount();
        // Papyrus defaults are not in the VM's function info, and the old bridge passed fewer arguments
        // (the VM fills the rest with None and the native marshallers fall back, e.g. Disable() -> false). So fewer is
        // allowed and padded with None, as before; only MORE than declared is refused.
        if (argList.size() > paramCount) {
            return {{"error", std::format("{} takes {} argument(s), got {}. Signature: {}", functionName, paramCount,
                                          argList.size(), signature)}};
        }

        auto dynArgsOwner = std::make_unique<DynamicArgs>();
        auto* dynArgs = dynArgsOwner.get();
        for (std::uint32_t i = 0; i < paramCount; i++) {
            RE::BSFixedString pname;
            RE::BSScript::TypeInfo ptype;
            func->GetParam(i, pname, ptype);
            const std::string pn = pname.c_str() ? pname.c_str() : "?";
            RE::BSScript::Variable v;
            if (i >= argList.size() || argList[i].is_null()) {
                // omitted or explicit null was None, as the old bridge sent. A
                // scalar parameter given None logs "received NONE to non-object argument" (Disable(bool)), and the
                // native then reads it as the type's zero anyway. Send that zero for an OMITTED scalar, so the
                // behaviour is unchanged and the warning goes; objects and an explicit null stay None.
                if (i >= argList.size() && !ptype.IsArray()) {
                    if (ptype.IsBool()) v.SetBool(false);
                    else if (ptype.IsInt()) v.SetSInt(0);
                    else if (ptype.IsFloat()) v.SetFloat(0.0f);
                    else if (ptype.IsString()) v.SetString("");
                }
                dynArgs->vars.push_back(v);
                continue;
            }
            const auto& arg = argList[i];
            std::string err;
            if (ptype.IsArray()) {
                err = "Argument '" + pn + "' is an array; call_papyrus_function cannot pass arrays";
            } else if (ptype.IsObject()) {
                RE::TESForm* f = nullptr;
                if (!(arg.is_object() && arg.contains("form") && arg["form"].is_string())) {
                    err = "Argument '" + pn + "' is " + TypeName(ptype) + ": pass it as {\"form\":\"<hex FormID>\"}";
                } else {
                    try { f = lockedLookup(Helpers::ParseFormId(arg["form"].get<std::string>())); } catch (...) {}
                    if (!f) {
                        err = "Form argument not found: " + arg["form"].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                    } else {
                        packForm(v, f);
                        // a failed pack leaves None; never send None while reporting a form was passed
                        if (v.IsNoneObject()) {
                            err = "Form argument could not be packed: " + arg["form"].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                        } else if (!PackedTypeFits(v, ptype)) {
                            // a script-class parameter (ParentActorScript extends Actor) is met by the
                            // script object ATTACHED to the form, which the native packing never sees. Use that bound
                            // object when the form has one of (a subclass of) the declared class.
                            bool bound = false;
                            auto* want = ptype.GetTypeInfo();
                            auto* pol = vm->impl->GetObjectHandlePolicy();
                            if (want && want->GetName() && pol) {
                                const auto h = pol->GetHandleForObject(f->GetFormType(), f);
                                RE::BSTSmartPointer<RE::BSScript::Object> obj;
                                if (h != pol->EmptyHandle() && vm->impl->FindBoundObject(h, want->GetName(), obj) && obj) {
                                    for (auto* t = obj->GetTypeInfo(); t && !bound; t = t->GetParent())
                                        bound = NameEquals(t->GetName(), want->GetName());
                                    if (bound) v.SetObject(obj, RE::BSScript::TypeInfo::RawType::kObject);
                                }
                            }
                            if (!bound)
                                err = "Argument '" + pn + "' must be " + TypeName(ptype) + "; " + arg["form"].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) +
                                      " is packed as " + PackedTypeName(v) + " and has no " + TypeName(ptype) + " script attached";
                        } else if (auto* want = ptype.GetTypeInfo(); want && want->GetName() &&
                                   !NameEquals(v.GetType().GetTypeInfo()->GetName(), want->GetName())) {
                            // A native compares the argument's packed type with
                            // the DECLARED one, so an Actor packed as Actor for an ObjectReference parameter was refused
                            // ("received incompatible arguments! Received types (Actor,float)") and PathToReference
                            // returned None. Re-pack as the declared type once PackedTypeFits has shown it is an ancestor.
                            RE::VMTypeID tid = 0;
                            if (vm->impl->GetTypeIDForScriptObject(RE::BSFixedString(want->GetName()), tid)) {
                                RE::BSScript::Variable dv;
                                RE::BSScript::PackHandle(&dv, f, tid);
                                // the re-pack is a find-or-create, so check it still resolves to this form
                                if (!dv.IsNoneObject() && dv.Unpack<RE::TESForm*>() == f) v = dv;
                                else err = "Form argument could not be packed as " + TypeName(ptype) + ": " +
                                           arg["form"].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                            } else {
                                // dispatching the old tag would only bring back the native's type error
                                err = "No VM type id for " + TypeName(ptype) + "; cannot pass " +
                                      arg["form"].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + " as it";
                            }
                        }
                    }
                }
            } else if (arg.is_object()) {
                err = "Argument '" + pn + "' is " + TypeName(ptype) + ", not a form";
            } else if (ptype.IsString()) {
                if (arg.is_string()) v.SetString(arg.get<std::string>()); else err = "Argument '" + pn + "' must be a string, got " + arg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            } else if (ptype.IsInt()) {
                if (arg.is_number_integer()) v.SetSInt(arg.get<std::int32_t>()); else err = "Argument '" + pn + "' must be an integer, got " + arg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            } else if (ptype.IsFloat()) {
                if (arg.is_number()) v.SetFloat(arg.get<float>()); else err = "Argument '" + pn + "' must be a number, got " + arg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            } else if (ptype.IsBool()) {
                if (arg.is_boolean()) v.SetBool(arg.get<bool>()); else err = "Argument '" + pn + "' must be true or false, got " + arg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            } else {
                err = "Argument '" + pn + "' has an unsupported type (" + TypeName(ptype) + ")";
            }
            if (!err.empty()) {
                return {{"error", err + ". Signature: " + signature}};   // dynArgsOwner frees it
            }
            dynArgs->vars.push_back(v);
        }
        SKSE::log::info("Calling Papyrus: {}{}", signature, selfHex.empty() ? "" : " on " + selfHex);

        // Create callback
        auto callback = RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>(new PapyrusCallback());
        auto* callbackPtr = static_cast<PapyrusCallback*>(callback.get());

        auto future = callbackPtr->promise.get_future();

        // Dispatch the call: a member call when "self" names a form, else a global (static) call
        bool dispatched = false;
        if (!selfHex.empty()) {
            RE::TESForm* self = nullptr;
            try { self = lockedLookup(Helpers::ParseFormId(selfHex)); } catch (...) {}
            if (!self) {
                return {{"error", "self form not found: " + selfHex}};
            }
            auto* policy = vm->impl->GetObjectHandlePolicy();
            if (!policy) {
                return {{"error", "VM handle policy not available"}};
            }
            const auto handle = policy->GetHandleForObject(self->GetFormType(), self);
            if (handle == policy->EmptyHandle()) {
                return {{"error", "no VM handle for self form: " + selfHex}};
            }
            RE::BSScript::IFunctionArguments* funcArgs = dynArgsOwner.get();
            dispatched = vm->impl->DispatchMethodCall(handle, RE::BSFixedString(className),
                                                      RE::BSFixedString(functionName), funcArgs, callback);
        } else {
            RE::BSScript::IFunctionArguments* funcArgs = dynArgsOwner.get();
            dispatched = vm->impl->DispatchStaticCall(
                RE::BSFixedString(className),
                RE::BSFixedString(functionName),
                funcArgs,
                callback);
        }

        if (!dispatched) {
            // a member call needs a script object bound to the form; a reference with no script attached
            // (most statics) has none, so the VM cannot dispatch. Say so, and name the native tools that work anyway.
            // a bound receiver can still fail later (stack creation, submit), so only blame the binding
            // when the lookup itself finds nothing.
            bool receiverBound = false;
            if (!selfHex.empty()) {
                auto* pol = vm->impl->GetObjectHandlePolicy();
                RE::TESForm* selfForm = nullptr;
                try { selfForm = lockedLookup(Helpers::ParseFormId(selfHex)); } catch (...) {}
                if (pol && selfForm) {
                    RE::BSTSmartPointer<RE::BSScript::Object> obj;
                    const auto h = pol->GetHandleForObject(selfForm->GetFormType(), selfForm);
                    receiverBound = h != pol->EmptyHandle() && vm->impl->FindBoundObject(h, className.c_str(), obj) && obj;
                }
            }
            if (!selfHex.empty() && receiverBound) {
                return {{"error", "Failed to dispatch Papyrus call: " + signature + " on " + selfHex +
                                  ". The form has a " + className + " script object bound, so the VM rejected the call "
                                  "itself (it could not create or queue the call); try again."}};
            }
            if (!selfHex.empty()) {
                return {{"error", "Failed to dispatch Papyrus call: " + signature + " on " + selfHex +
                                  ". That form has no script object bound to " + className +
                                  " (usual for a reference with no script attached, e.g. a static). For Disable / "
                                  "Enable use disable_ref / enable_ref, which call the engine directly."}};
            }
            return {{"error", "Failed to dispatch Papyrus call: " + signature}};
        }

        if (noWait) {
            return {{"dispatched", true}, {"noWait", true}, {"className", className}, {"functionName", functionName}};
        }

        // Wait for result with timeout
        auto status = future.wait_for(std::chrono::seconds(5));
        if (status == std::future_status::timeout) {
            return {{"error", "Papyrus call timed out: " + className + "." + functionName},
                    {"note", "Function may have completed but result was not received in time"}};
        }

        auto result = future.get();
        result["className"] = className;
        result["functionName"] = functionName;
        result["signature"] = signature;
        return result;
    }

}
