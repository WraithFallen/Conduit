// PexProbe.h -- adds log lines to a compiled Papyrus script (.pex), without its source. Engine-independent: test/test_pexprobe.cpp
// runs it over every script of an install. The new code is put in front of existing instructions; nothing of the script's
// own code is changed except the distances of jumps over it.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Conduit::Pex {

using Bytes = std::vector<std::uint8_t>;

inline std::string Low(std::string_view s) {
    std::string o(s);
    for (auto& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

struct Value {
    std::uint8_t type = 0;   // 0 none, 1 name, 2 text, 3 int, 4 float, 5 bool
    std::uint32_t v = 0;     // text index, or the raw bits
};
struct Instruction { std::uint8_t op = 0; std::vector<Value> args; };   // a call's extra arguments follow, without their count
struct Named { std::uint16_t name = 0, type = 0; };
struct Function {
    std::uint16_t name = 0;   // unused for a property's get / set
    std::uint16_t type = 0, doc = 0;
    std::uint32_t userFlags = 0;
    std::uint8_t flags = 0;   // 1 global, 2 native
    std::vector<Named> params, locals;
    std::vector<Instruction> code;
};
struct Variable { std::uint16_t name, type; std::uint32_t userFlags; Value value; };
struct Property { std::uint16_t name, type, doc; std::uint32_t userFlags; std::uint8_t flags; std::uint16_t autoVar; Function get, set; };
struct State { std::uint16_t name; std::vector<Function> functions; };
struct Object {
    std::uint16_t name, parent, doc; std::uint32_t userFlags; std::uint16_t autoState;
    std::uint32_t oddSize = 0;   // one compiler writes the size wrong (bytes reversed); the game does not mind, so it stays
    std::vector<Variable> variables; std::vector<Property> properties; std::vector<State> states;
};
struct Lines { std::uint16_t object, state, function; std::uint8_t type; std::vector<std::uint16_t> numbers; };

struct File {
    Bytes head;   // magic, versions, game, time, source / user / machine names: kept as they are
    std::vector<std::string> texts;
    bool hasDebug = false;
    std::uint64_t debugTime = 0;
    std::vector<Lines> lines;
    std::vector<std::pair<std::uint16_t, std::uint8_t>> userFlags;
    std::vector<Object> objects;

    const std::string& Text(std::uint32_t i) const { return i < texts.size() ? texts[i] : throw std::runtime_error("the file is damaged: text number"); }
    std::uint16_t Add(const std::string& s) {
        for (std::size_t i = 0; i < texts.size(); ++i) if (texts[i] == s) return static_cast<std::uint16_t>(i);
        if (texts.size() >= 0xFFFF || s.size() > 0xFFFF) throw std::runtime_error("the script has no room for more texts");
        texts.push_back(s);
        return static_cast<std::uint16_t>(texts.size() - 1);
    }
};

inline constexpr std::uint8_t kFixed[0x24] = { 0, 3,3,3,3,3,3,3,3,3, 2,2,2,2,2, 3,3,3,3,3, 1,2,2, 3,2,3, 1,3,3,3, 2,2,3,3,4,4 };
inline constexpr std::uint8_t kCast = 0x0E, kJmp = 0x14, kJmpT = 0x15, kJmpF = 0x16, kCallMethod = 0x17, kCallStatic = 0x19, kReturn = 0x1A, kStrCat = 0x1B;
inline bool Variadic(std::uint8_t op) { return op >= kCallMethod && op <= kCallStatic; }

class In {
public:
    explicit In(const Bytes& d) : m_d(d) {}
    std::uint64_t N(int n) {
        if (m_d.size() - at < static_cast<std::size_t>(n)) throw std::runtime_error("the file is cut short or damaged");
        std::uint64_t v = 0;
        for (int i = 0; i < n; ++i) v = v << 8 | m_d[at++];
        return v;
    }
    std::uint8_t U8() { return static_cast<std::uint8_t>(N(1)); }
    std::uint16_t U16() { return static_cast<std::uint16_t>(N(2)); }
    std::uint32_t U32() { return static_cast<std::uint32_t>(N(4)); }
    std::string Str() {
        const std::size_t n = U16();
        if (m_d.size() - at < n) throw std::runtime_error("the file is cut short or damaged");
        std::string s(reinterpret_cast<const char*>(m_d.data()) + at, n);
        at += n;
        return s;
    }
    Value Val() {
        Value v;
        v.type = U8();
        switch (v.type) {
            case 0: break;
            case 1: case 2: v.v = U16(); break;
            case 3: case 4: v.v = U32(); break;
            case 5: v.v = U8(); break;
            default: throw std::runtime_error("the file is damaged: unknown value type");
        }
        return v;
    }
    bool End() const { return at == m_d.size(); }
    std::size_t at = 0;

private:
    const Bytes& m_d;
};

class Out {
public:
    Bytes d;
    void N(std::uint64_t v, int n) { for (int i = n; i-- > 0;) d.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
    void Count(std::size_t n) { if (n > 0xFFFF) throw std::runtime_error("the script got too long"); N(n, 2); }
    void Str(const std::string& s) { Count(s.size()); d.insert(d.end(), s.begin(), s.end()); }
    void Val(const Value& v) { N(v.type, 1); if (v.type) N(v.v, v.type <= 2 ? 2 : v.type == 5 ? 1 : 4); }
};

inline Function ReadBody(In& r) {
    Function f;
    f.type = r.U16(); f.doc = r.U16(); f.userFlags = r.U32(); f.flags = r.U8();
    for (auto* list : { &f.params, &f.locals }) for (auto n = r.U16(); n; --n) { Named x; x.name = r.U16(); x.type = r.U16(); list->push_back(x); }
    for (auto n = r.U16(); n; --n) {
        Instruction i;
        i.op = r.U8();
        if (i.op >= sizeof(kFixed)) throw std::runtime_error("the file is damaged, or from another game: unknown instruction");
        for (int k = 0; k < kFixed[i.op]; ++k) i.args.push_back(r.Val());
        if (Variadic(i.op)) {
            const auto c = r.Val();
            if (c.type != 3 || c.v > 0xFFFF) throw std::runtime_error("the file is damaged: argument count");
            for (std::uint32_t k = 0; k < c.v; ++k) i.args.push_back(r.Val());
        }
        f.code.push_back(std::move(i));
    }
    return f;
}

inline void WriteBody(Out& w, const Function& f) {
    w.N(f.type, 2); w.N(f.doc, 2); w.N(f.userFlags, 4); w.N(f.flags, 1);
    for (const auto* list : { &f.params, &f.locals }) { w.Count(list->size()); for (const auto& x : *list) { w.N(x.name, 2); w.N(x.type, 2); } }
    w.Count(f.code.size());
    for (const auto& i : f.code) {
        w.N(i.op, 1);
        for (std::size_t k = 0; k < i.args.size(); ++k) {
            if (Variadic(i.op) && k == kFixed[i.op]) w.Val({ 3, static_cast<std::uint32_t>(i.args.size() - k) });
            w.Val(i.args[k]);
        }
        if (Variadic(i.op) && i.args.size() == kFixed[i.op]) w.Val({ 3, 0 });
    }
}

inline File Parse(const Bytes& d) {
    In r(d);
    File f;
    if (r.U32() != 0xFA57C0DE) throw std::runtime_error("not a compiled Skyrim script");
    r.N(4); r.N(8); r.Str(); r.Str(); r.Str();
    f.head.assign(d.begin(), d.begin() + static_cast<std::ptrdiff_t>(r.at));
    for (auto n = r.U16(); n; --n) f.texts.push_back(r.Str());
    f.hasDebug = r.U8() != 0;
    if (f.hasDebug) {
        f.debugTime = r.N(8);
        for (auto n = r.U16(); n; --n) {
            Lines l;
            l.object = r.U16(); l.state = r.U16(); l.function = r.U16(); l.type = r.U8();
            for (auto k = r.U16(); k; --k) l.numbers.push_back(r.U16());
            f.lines.push_back(std::move(l));
        }
    }
    for (auto n = r.U16(); n; --n) { const auto a = r.U16(); f.userFlags.emplace_back(a, r.U8()); }
    for (auto n = r.U16(); n; --n) {
        Object o{};
        o.name = r.U16();
        const auto from = r.at;
        const auto size = r.U32();
        o.parent = r.U16(); o.doc = r.U16(); o.userFlags = r.U32(); o.autoState = r.U16();
        for (auto k = r.U16(); k; --k) { Variable v{}; v.name = r.U16(); v.type = r.U16(); v.userFlags = r.U32(); v.value = r.Val(); o.variables.push_back(v); }
        for (auto k = r.U16(); k; --k) {
            Property p{};
            p.name = r.U16(); p.type = r.U16(); p.doc = r.U16(); p.userFlags = r.U32(); p.flags = r.U8();
            if (p.flags & 4) p.autoVar = r.U16();
            else { if (p.flags & 1) p.get = ReadBody(r); if (p.flags & 2) p.set = ReadBody(r); }
            o.properties.push_back(std::move(p));
        }
        for (auto k = r.U16(); k; --k) {
            State s{};
            s.name = r.U16();
            for (auto j = r.U16(); j; --j) { const auto name = r.U16(); auto fn = ReadBody(r); fn.name = name; s.functions.push_back(std::move(fn)); }
            o.states.push_back(std::move(s));
        }
        if (r.at - from != size) o.oddSize = size;   // the rest of the file still has to fit exactly
        f.objects.push_back(std::move(o));
    }
    if (!r.End()) throw std::runtime_error("the file is damaged: more data than expected");
    return f;
}

inline Bytes Write(const File& f) {
    Out w;
    w.d = f.head;
    w.Count(f.texts.size());
    for (const auto& s : f.texts) w.Str(s);
    w.N(f.hasDebug, 1);
    if (f.hasDebug) {
        w.N(f.debugTime, 8);
        w.Count(f.lines.size());
        for (const auto& l : f.lines) { w.N(l.object, 2); w.N(l.state, 2); w.N(l.function, 2); w.N(l.type, 1); w.Count(l.numbers.size()); for (const auto n : l.numbers) w.N(n, 2); }
    }
    w.Count(f.userFlags.size());
    for (const auto& [a, b] : f.userFlags) { w.N(a, 2); w.N(b, 1); }
    w.Count(f.objects.size());
    for (const auto& o : f.objects) {
        w.N(o.name, 2);
        const auto at = w.d.size();
        w.N(0, 4);
        w.N(o.parent, 2); w.N(o.doc, 2); w.N(o.userFlags, 4); w.N(o.autoState, 2);
        w.Count(o.variables.size());
        for (const auto& v : o.variables) { w.N(v.name, 2); w.N(v.type, 2); w.N(v.userFlags, 4); w.Val(v.value); }
        w.Count(o.properties.size());
        for (const auto& p : o.properties) {
            w.N(p.name, 2); w.N(p.type, 2); w.N(p.doc, 2); w.N(p.userFlags, 4); w.N(p.flags, 1);
            if (p.flags & 4) w.N(p.autoVar, 2);
            else { if (p.flags & 1) WriteBody(w, p.get); if (p.flags & 2) WriteBody(w, p.set); }
        }
        w.Count(o.states.size());
        for (const auto& s : o.states) { w.N(s.name, 2); w.Count(s.functions.size()); for (const auto& fn : s.functions) { w.N(fn.name, 2); WriteBody(w, fn); } }
        const auto size = o.oddSize ? o.oddSize : static_cast<std::uint32_t>(w.d.size() - at);
        for (int i = 0; i < 4; ++i) w.d[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(size >> (24 - 8 * i));
    }
    return w.d;
}

struct Ask {
    std::set<std::string> functions;   // lower case, "Name" or "State.Name"; empty = all
    std::vector<std::string> watch;    // the script's own variables or automatic properties, shown at start and end
    bool lines = false;                // a log line for every source line that runs
};
struct Done { std::vector<std::string> functions, unknown; std::string note; };

inline constexpr const char* kMark = "VAHLOKPROBE ";

inline Done Probe(File& f, const Ask& ask) {
    if (f.objects.size() != 1) throw std::runtime_error("the file does not hold exactly one class");
    auto& o = f.objects[0];
    const std::string cls = f.Text(o.name);
    Done done;
    std::set<std::string> found;

    std::vector<std::pair<std::string, std::uint16_t>> watch;   // shown name -> variable
    for (const auto& want : ask.watch) {
        const auto w = Low(want);
        bool hit = false;
        for (const auto& v : o.variables) if (Low(f.Text(v.name)) == w) { watch.emplace_back(want, v.name); hit = true; break; }
        for (const auto& p : o.properties) if (!hit && p.flags & 4 && Low(f.Text(p.name)) == w) { watch.emplace_back(want, p.autoVar); hit = true; }
        if (!hit) done.unknown.push_back(want);
    }
    if (ask.lines && !f.hasDebug) done.note = "the author compiled this script without line numbers: no line steps";

    const auto fresh = [&f](std::string n) {   // a name the script does not use, in any letters
        while (std::ranges::any_of(f.texts, [&](const std::string& t) { return Low(t) == n; })) n += '_';
        return f.Add(n);
    };
    const auto tText = f.Add("String"), tNone = f.Add("None"), sText = fresh("::vprobe_s"), sPart = fresh("::vprobe_t"), sNone = fresh("::vprobe_n");
    const auto kDebug = f.Add("Debug"), kTrace = f.Add("Trace"), kSelf = f.Add("self");
    const auto name = [](std::uint16_t i) { return Value{ 1, i }; };
    const auto text = [&](const std::string& s) { return Value{ 2, f.Add(s) }; };

    for (auto& st : o.states) {
        for (auto& fn : st.functions) {
            const auto fname = f.Text(fn.name), sname = f.Text(st.name);
            const auto full = sname.empty() ? fname : sname + "." + fname;
            const bool wanted = ask.functions.empty() || ask.functions.contains(Low(fname)) || ask.functions.contains(Low(full));
            if (!wanted || (ask.functions.empty() && (Low(fname) == "getstate" || Low(fname) == "gotostate"))) continue;   // the compiler's own two, only by name
            found.insert(Low(fname));
            found.insert(Low(full));
            if (fn.flags & 2) { done.unknown.push_back(full + " (made by the game or a plugin)"); continue; }

            if (fn.params.size() + fn.locals.size() > 0x7FF0) throw std::runtime_error(full + " has too many variables of its own");

            using Block = std::vector<Instruction>;
            const auto trace = [&](Block& b, const Value& what) { b.push_back({ kCallStatic, { name(kDebug), name(kTrace), name(sNone), what, { 3, 0 } } }); };
            const auto part = [&](Block& b, const std::string& label, const Value& v) {
                b.push_back({ kStrCat, { name(sText), name(sText), text(label) } });
                b.push_back({ kCast, { name(sPart), v } });
                b.push_back({ kStrCat, { name(sText), name(sText), name(sPart) } });
            };
            const auto seen = [&](Block& b) { for (const auto& [n, v] : watch) part(b, " | " + n + " = ", name(v)); };
            const auto start = [&](Block& b, const std::string& s) { b.push_back({ 0x0D, { name(sText), text(kMark + cls + "." + s) } }); };   // assign

            Block enter;
            start(enter, full + "(");
            for (std::size_t i = 0; i < fn.params.size(); ++i) part(enter, (i ? ", " : "") + f.Text(fn.params[i].name) + " = ", name(fn.params[i].name));
            enter.push_back({ kStrCat, { name(sText), name(sText), text(")") } });
            if (!(fn.flags & 1)) { part(enter, " on ", name(kSelf)); seen(enter); }
            trace(enter, name(sText));

            Lines* lines = nullptr;
            for (auto& l : f.lines)
                if (l.type == 0 && l.object == o.name && l.state == st.name && l.function == fn.name && l.numbers.size() == fn.code.size()) lines = &l;

            const auto leave = [&](Block& b, const Value* v) {
                start(b, full);
                if (v && v->type) part(b, " returns ", *v);
                else b.push_back({ kStrCat, { name(sText), name(sText), text(" ends") } });
                if (!(fn.flags & 1)) seen(b);
                trace(b, name(sText));
            };

            const std::size_t n = fn.code.size();
            std::vector<Block> before(n + 1);
            std::set<std::size_t> target;
            for (std::size_t i = 0; i < n; ++i) {
                const auto& c = fn.code[i];
                if (c.op >= kJmp && c.op <= kJmpF) {
                    const auto& a = c.args[c.op == kJmp ? 0 : 1];
                    if (a.type != 3) throw std::runtime_error("the file is damaged: a jump without a distance");
                    const auto to = static_cast<std::int64_t>(i) + static_cast<std::int32_t>(a.v);
                    if (to < 0 || to > static_cast<std::int64_t>(n)) throw std::runtime_error("the file is damaged: a jump out of its function");
                    target.insert(static_cast<std::size_t>(to));
                }
            }
            for (std::size_t i = 0; i < n; ++i) {
                if (ask.lines && lines && (!i || lines->numbers[i] != lines->numbers[i - 1] || target.contains(i))) trace(before[i], text(kMark + cls + "." + full + " line " + std::to_string(lines->numbers[i])));
                if (fn.code[i].op == kReturn) leave(before[i], &fn.code[i].args[0]);
            }
            if (!n || fn.code[n - 1].op != kReturn) leave(before[n], nullptr);

            std::vector<std::size_t> at(n + 1);   // where a jump to the old place goes now: in front of what was added there
            std::size_t pos = enter.size();
            for (std::size_t i = 0; i <= n; ++i) { at[i] = pos; pos += before[i].size() + 1; }
            std::vector<Instruction> code = enter;
            std::vector<std::uint16_t> numbers(enter.size(), lines && n ? lines->numbers[0] : 0);
            for (std::size_t i = 0; i <= n; ++i) {
                code.insert(code.end(), before[i].begin(), before[i].end());
                numbers.insert(numbers.end(), before[i].size() + (i < n), lines && n ? lines->numbers[i < n ? i : n - 1] : 0);
                if (i == n) break;
                auto c = fn.code[i];
                if (c.op >= kJmp && c.op <= kJmpF) {
                    auto& a = c.args[c.op == kJmp ? 0 : 1];
                    const auto to = static_cast<std::int64_t>(i) + static_cast<std::int32_t>(a.v);
                    a.v = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int64_t>(at[static_cast<std::size_t>(to)]) - static_cast<std::int64_t>(code.size())));
                }
                code.push_back(std::move(c));
            }
            if (code.size() > 0xFFFF) throw std::runtime_error(full + " got too long");
            fn.code = std::move(code);
            if (lines) lines->numbers = std::move(numbers);
            fn.locals.push_back({ sText, tText });
            fn.locals.push_back({ sPart, tText });
            fn.locals.push_back({ sNone, tNone });
            done.functions.push_back(full);
        }
    }
    for (const auto& want : ask.functions) if (!found.contains(want)) done.unknown.push_back(want);
    return done;
}

}  // namespace Conduit::Pex
