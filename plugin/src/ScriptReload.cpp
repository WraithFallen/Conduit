#include "ScriptReload.h"
#include "PexProbe.h"

#include <RE/Skyrim.h>
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string_view>
#include <vector>

// The game's script engine can link a class again from its file (IVirtualMachine::ReloadType). Script objects that
// exist keep their variables, so a file with other variables, or one that does not load, would break them. The file is read
// here first, and only the same class with the same parent and the same variables goes through. Functions may change, come
// and go. A call already running finishes with the old function.
namespace Conduit::ScriptReload {
namespace {
    using Type = RE::BSScript::ObjectTypeInfo;
    using Function = RE::BSTSmartPointer<RE::BSScript::IFunction>;

    std::string Lower(std::string_view s) { return Pex::Low(s); }

    struct Var { std::string name, type; };

    std::vector<Var> Variables(const Pex::File& f) {   // by name, as the engine numbers them
        std::vector<Var> out;
        for (const auto& v : f.objects.at(0).variables) out.push_back({ f.Text(v.name), f.Text(v.type) });
        std::ranges::sort(out, {}, [](const Var& v) { return Lower(v.name); });
        return out;
    }

    // The game's own copy: loose or in an archive, whichever wins
    Pex::Bytes GameFile(const std::string& script) {
        RE::BSResourceNiBinaryStream s("scripts\\" + script + ".pex");
        if (!s.good() || !s.stream || !s.stream->totalSize) throw std::runtime_error("the game has no file scripts\\" + script + ".pex");
        Pex::Bytes d(s.stream->totalSize);
        if (!s.read(reinterpret_cast<char*>(d.data()), static_cast<std::uint32_t>(d.size()))) throw std::runtime_error("scripts\\" + script + ".pex could not be read");
        return d;
    }

    // New code goes to the engine by way of one file of our own, Data\Scripts\VahlokProbe.pex, so no mod's file is ever written.
    // This stands in front of the game's loader during one reload: asked for that class it names our file, every other class
    // (the engine may load some on other threads meanwhile) goes straight through. Same three functions as RE::BSScript::ILoader.
    constexpr const char* kCarrier = "VahlokProbe";
    struct Detour {
        virtual ~Detour() = default;
        virtual RE::BSScript::ILoader* Clone() { return real->Clone(); }
        virtual void SetScriptStore(const RE::BSTSmartPointer<RE::BSScript::IStore>& s) { real->SetScriptStore(s); }
        virtual bool GetClass(const char* name, RE::BSScript::UnlinkedTypes::Object& o) {
            struct In { std::atomic<int>& n; explicit In(std::atomic<int>& a) : n(a) { ++n; } ~In() { --n; } } in(inside);
            const bool ours = name && ::GetCurrentThreadId() == thread && !_stricmp(name, target.c_str());
            const bool ok = real->GetClass(ours ? kCarrier : name, o);
            if (ours && ok) o.className = target.c_str();   // from here on it is the script itself
            return ok;
        }
        RE::BSScript::ILoader* real = nullptr;
        std::string target;
        DWORD thread = 0;
        std::atomic<int> inside{ 0 };
    };

    bool Relink(RE::BSScript::Internal::VirtualMachine* vm, const std::string& script, Pex::File* file) {
        if (!file) return vm->ReloadType(script.c_str());
        // the loader looks for the class by the name it asked for
        const auto was = file->objects[0].name;
        file->objects[0].name = file->Add(kCarrier);
        for (auto& l : file->lines) if (l.object == was) l.object = file->objects[0].name;
        const auto bytes = Pex::Write(*file);
        {
            std::fstream f("Data\\Scripts\\VahlokProbe.pex", std::ios::binary | std::ios::in | std::ios::out);   // in place: it must be there since launch
            if (!f) throw std::runtime_error("Data\\Scripts\\VahlokProbe.pex is missing: it comes with Conduit and must be there when the game starts");
            f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            if (!f.flush()) throw std::runtime_error("Data\\Scripts\\VahlokProbe.pex could not be written");
        }
        std::error_code ec;
        std::filesystem::resize_file("Data\\Scripts\\VahlokProbe.pex", bytes.size(), ec);
        if (ec) throw std::runtime_error("Data\\Scripts\\VahlokProbe.pex could not be cut to size");
        static Detour s_detour;
        s_detour.real = vm->linker.loader;
        struct Back {   // whatever happens in between
            RE::BSScript::Internal::VirtualMachine* vm;
            ~Back() { vm->linker.loader = s_detour.real; while (s_detour.inside.load()) ::SwitchToThread(); }
        } back{ vm };
        s_detour.target = script;
        s_detour.thread = ::GetCurrentThreadId();
        vm->linker.loader = reinterpret_cast<RE::BSScript::ILoader*>(&s_detour);
        return vm->ReloadType(script.c_str());
    }

    std::vector<Var> Variables(const Type& t) {
        std::vector<Var> out;
        const auto* v = t.GetVariableIter();
        for (std::uint32_t i = 0; i < t.GetNumVariables(); ++i) out.push_back({ v[i].name.c_str(), v[i].type.TypeAsString() });
        return out;
    }

    // Where the two lists part, in words; empty when they are the same.
    std::string Difference(const std::vector<Var>& game, const std::vector<Var>& file) {
        std::map<std::string, const Var*> have, want;
        for (const auto& v : game) have[Lower(v.name)] = &v;
        for (const auto& v : file) want[Lower(v.name)] = &v;
        std::string out;
        const auto add = [&](const std::string& s) { out += out.empty() ? s : ", " + s; };
        for (const auto& [n, v] : want)
            if (!have.contains(n)) add(v->name + " is new");
            else if (Lower(have[n]->type) != Lower(v->type)) add(v->name + " was " + have[n]->type + ", now " + v->type);
        for (const auto& [n, v] : have) if (!want.contains(n)) add(v->name + " is gone");
        return out;
    }

    // Every function by "state.name". Held here, the old ones stay alive for the comparison (and their texts with them, so
    // the same text has the same address in the new code).
    std::map<std::string, Function> Functions(const Type& t) {
        std::map<std::string, Function> out;
        const auto put = [&](const char* kind, const Function& f) { if (f) out[std::string(kind) + f->GetName().c_str()] = f; };
        const auto* g = t.GetGlobalFuncIter();
        for (std::uint32_t i = 0; i < t.GetNumGlobalFuncs(); ++i) put("", g[i].func);
        const auto* m = t.GetMemberFuncIter();
        for (std::uint32_t i = 0; i < t.GetNumMemberFuncs(); ++i) put("", m[i].func);
        const auto* s = t.GetNamedStateIter();
        for (std::uint32_t i = 0; i < t.GetNumNamedStates(); ++i) {
            // read by CommonLib's own kFuncOffsetShift: its bit field keeps only 9 bits of the distance
            using State = Type::NamedStateInfo;
            const auto packed = *reinterpret_cast<const std::uint32_t*>(&s[i].name + 1);
            const auto* f = reinterpret_cast<const State::Func*>(reinterpret_cast<const std::byte*>(&s[i]) + (packed >> State::kFuncOffsetShift));
            for (std::uint32_t k = 0; k < (packed & State::kFuncCountMask); ++k) put((std::string(s[i].name.c_str()) + ".").c_str(), f[k].func);
        }
        const auto* p = t.GetPropertyIter();
        for (std::uint32_t i = 0; i < t.GetNumProperties(); ++i) {
            if (p[i].info.getFunction) out[std::string("get ") + p[i].name.c_str()] = p[i].info.getFunction;
            if (p[i].info.setFunction) out[std::string("set ") + p[i].name.c_str()] = p[i].info.setFunction;
        }
        return out;
    }

    bool SameSignature(const Function& a, const Function& b) {
        if (a->GetReturnType().TypeAsString() != b->GetReturnType().TypeAsString() || a->GetParamCount() != b->GetParamCount() || a->GetIsStatic() != b->GetIsStatic()) return false;
        for (std::uint32_t i = 0; i < a->GetParamCount(); ++i) {
            RE::BSFixedString n;
            RE::BSScript::TypeInfo x, y;
            a->GetParam(i, n, x);
            b->GetParam(i, n, y);
            if (x.TypeAsString() != y.TypeAsString()) return false;
        }
        return true;
    }

    bool SameCode(const Function& a, const Function& b) {
        if (a->GetIsNative() || b->GetIsNative()) return a->GetIsNative() == b->GetIsNative();
        const auto& x = static_cast<const RE::BSScript::Internal::ScriptFunction*>(a.get())->instructions;
        const auto& y = static_cast<const RE::BSScript::Internal::ScriptFunction*>(b.get())->instructions;
        return x.numInstructionBits == y.numInstructionBits &&
               (!x.numInstructionBits || (x.instructions && y.instructions && !std::memcmp(x.instructions, y.instructions, (x.numInstructionBits + 7) / 8)));
    }
}

namespace {
json Swap(const std::string& script, Pex::File& c, bool ownFile, bool checkOnly) {   // ownFile: not the game's own copy
    auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
    if (!vm) return { { "error", "the script engine is not up yet" } };
    if (c.objects.size() != 1) return { { "error", "the file does not hold exactly one class" } };
    if (const auto n = c.Text(c.objects[0].name); Lower(n) != Lower(script)) return { { "error", "the file holds the class " + n } };
    const auto fileParent = c.Text(c.objects[0].parent);

    RE::BSTSmartPointer<Type> type;
    if (!vm->GetScriptObjectTypeNoLoad1(RE::BSFixedString(script.c_str()), type) || !type || !type->IsLinked())
        return { { "loaded", false }, { "error", "the game has not used this script yet: it will read its file when it does" } };
    if (type->linkedValid != Type::LinkValidState::kLinkedValid) return { { "error", "the game could not load this script at start; relaunch with the corrected file" } };

    const std::string parent = type->GetParent() ? type->GetParent()->GetName() : "";
    if (Lower(parent) != Lower(fileParent)) return { { "error", "the new file extends " + fileParent + ", the loaded script " + parent + ": relaunch" } };
    const auto before = Variables(*type);
    if (const auto d = Difference(before, Variables(c)); !d.empty())
        return { { "error", "the variables or automatic properties changed (" + d + "): scripts already attached cannot take that, so relaunch" } };
    auto old = Functions(*type);
    for (const auto& [n, f] : old)
        if (f->GetIsNative()) return { { "error", "this script has functions made by the game or a plugin (" + n + "): it cannot be swapped" } };
    if (checkOnly) return { { "loaded", true }, { "canSwap", true }, { "functions", old.size() } };

    std::vector<RE::BSFixedString> keep;   // the names stay the same strings through the swap
    for (const auto& v : before) keep.emplace_back(v.name.c_str());

    const auto linked = [&] { return type->linkedValid == Type::LinkValidState::kLinkedValid; };
    const bool ok = Relink(vm, script, ownFile ? &c : nullptr) && linked();
    if (!ok && ownFile && vm->ReloadType(script.c_str()) && linked())
        return { { "error", "the game could not link the new code (the Papyrus log says why); the original is running again" } };
    if (!ok)
        return { { "error", "the game could not link the new file and this script is dead for this session. Relaunch without saving, with the old file or a corrected one. The Papyrus log says why" } };
    const auto after = Variables(*type);
    const bool sameOrder = std::ranges::equal(before, after, [](const Var& a, const Var& b) { return Lower(a.name) == Lower(b.name) && Lower(a.type) == Lower(b.type); });
    if (!sameOrder) return { { "error", "swapped, but the game numbered the variables in another order: values are mixed up. Relaunch without saving" } };

    json changed = json::array(), added = json::array(), removed = json::array(), calls = json::array();
    const auto now = Functions(*type);
    for (const auto& [n, f] : now) {
        const auto was = old.find(n);
        if (was == old.end()) added.push_back(n);
        else if (const bool sig = SameSignature(was->second, f); !sig || !SameCode(was->second, f)) {
            changed.push_back(n);
            if (!sig) calls.push_back(n);
        }
    }
    for (const auto& [n, f] : old) if (!now.contains(n)) { removed.push_back(n); calls.push_back(n); }
    json out = { { "swapped", type->GetName() }, { "functions", now.size() }, { "changed", changed }, { "added", added }, { "removed", removed } };
    if (!calls.empty()) out["callersMustMatch"] = calls;   // gone, or with other arguments: scripts that call them were compiled for the old form
    return out;
}

bool Named(const std::string& script) { return !script.empty() && script.find_first_of("\\/.:") == std::string::npos; }

std::set<std::string> g_probed;   // lower case
}

json Reload(const std::string& script, const std::string& from, bool checkOnly) {
    if (!Named(script)) return { { "error", "script is a class name, without a folder or .pex" } };
    try {
        Pex::Bytes d;
        if (from.empty()) d = GameFile(script);
        else {
            std::ifstream f(std::filesystem::path(reinterpret_cast<const char8_t*>(from.c_str())), std::ios::binary);
            d.assign(std::istreambuf_iterator<char>(f), {});
            if (d.empty()) return { { "error", "from cannot be read: " + from } };
        }
        auto file = Pex::Parse(d);
        json out = Swap(script, file, !from.empty(), checkOnly);
        if (out.contains("swapped")) {
            g_probed.erase(Lower(script));
            if (out["changed"].empty() && out["added"].empty() && out["removed"].empty()) out["note"] = "the code is the same as before";
        }
        return out;
    } catch (const std::exception& e) { return { { "error", script + ": " + e.what() } }; }
}

json Probe(const json& params) {
    const auto script = params.value("script", std::string());
    if (params.value("off", false)) {
        const auto which = script.empty() ? std::vector<std::string>(g_probed.begin(), g_probed.end()) : std::vector<std::string>{ script };
        json done = json::array(), failed = json::array();
        for (const auto& w : which) { json r = Reload(w, "", false); if (r.contains("swapped")) done.push_back(r["swapped"]); else failed.push_back(r.value("error", w)); }
        json out = { { "originalCodeBack", done } };
        if (!failed.empty()) out["failed"] = failed;
        return out;
    }
    if (!Named(script)) return { { "error", "script is a class name, without a folder or .pex" }, { "probed", g_probed } };
    try {
        Pex::Ask ask;
        for (const auto& f : params.value("functions", json::array())) ask.functions.insert(Lower(f.get<std::string>()));
        for (const auto& w : params.value("watch", json::array())) ask.watch.push_back(w.get<std::string>());
        ask.lines = params.value("lines", false);
        auto f = Pex::Parse(GameFile(script));   // always from the game's own copy: a second probe replaces the first
        const auto done = Pex::Probe(f, ask);
        if (done.functions.empty()) return { { "error", "nothing to probe" }, { "unknown", done.unknown } };
        json out = Swap(script, f, true, false);
        if (!out.contains("swapped")) return out;
        g_probed.insert(Lower(script));
        json r = { { "probing", out["swapped"] }, { "functions", done.functions }, { "mark", Pex::kMark } };
        if (!done.unknown.empty()) r["unknown"] = done.unknown;
        if (!done.note.empty()) r["note"] = done.note;
        return r;
    } catch (const std::exception& e) { return { { "error", script + ": " + e.what() } }; }
}

}  // namespace Conduit::ScriptReload
