// Offline: every .pex under the given folders is read, written back (must be byte-identical), probed in full, and read again.
//   cl /std:c++20 /EHsc /O2 /W4 /I src test\test_pexprobe.cpp && test_pexprobe.exe <folder>... [--keep <dir> <n>]
#include "PexProbe.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
namespace fs = std::filesystem;
using namespace Conduit::Pex;
int main(int argc, char** argv) {
    std::size_t files = 0, broken = 0, bad = 0, functions = 0, jumps = 0, kept = 0, keep = 0; fs::path dir;
    std::vector<fs::path> in;
    for (int i = 1; i < argc; ++i) if (std::string(argv[i]) == "--keep") { dir = argv[i + 1]; keep = std::stoul(argv[i + 2]); i += 2; } else in.push_back(argv[i]);
    for (const auto& root : in) for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied), end; it != end; ++it) {
        if (Low(it->path().extension().string()) != ".pex") continue;
        std::ifstream s(it->path(), std::ios::binary); const Bytes d((std::istreambuf_iterator<char>(s)), {});
        ++files; File f;
        try { f = Parse(d); } catch (const std::exception& e) { ++broken; if (broken < 8) std::printf("  not read: %s: %s\n", it->path().string().c_str(), e.what()); continue; }
        try {
            if (Write(f) != d) { ++bad; std::printf("  CHANGED by reading and writing: %s\n", it->path().string().c_str()); continue; }
            const auto old = f;
            Ask a; a.lines = true;
            for (const auto& v : f.objects.at(0).variables) if (a.watch.size() < 2) a.watch.push_back(f.Text(v.name));
            const auto r = Probe(f, a); functions += r.functions.size();
            const auto out = Write(f); const auto back = Parse(out);
            if (Write(back) != out) { ++bad; std::printf("  UNSTABLE: %s\n", it->path().string().c_str()); }
            // follow each old jump: it must reach the same old instruction, over added code only
            for (std::size_t st = 0; st < old.objects[0].states.size(); ++st) for (std::size_t k = 0; k < old.objects[0].states[st].functions.size(); ++k) {
                const auto& x = old.objects[0].states[st].functions[k].code; const auto& y = back.objects[0].states[st].functions[k].code;
                const auto mine = [&](const Instruction& i) { for (const auto& v : i.args) if (v.type == 1 && back.Text(v.v).starts_with("::vprobe_")) return true; return false; };
                std::vector<std::size_t> where; for (std::size_t i = 0; i < y.size(); ++i) if (!mine(y[i])) where.push_back(i);
                if (where.size() != x.size()) { ++bad; std::printf("  LOST CODE: %s\n", it->path().string().c_str()); continue; }
                where.push_back(y.size());
                for (std::size_t i = 0; i < x.size(); ++i) {
                    if (x[i].op != y[where[i]].op) { ++bad; break; }
                    if (x[i].op < kJmp || x[i].op > kJmpF) continue;
                    ++jumps; const auto q = [](const Instruction& c) { return static_cast<std::int32_t>(c.args[c.op == kJmp ? 0 : 1].v); };
                    auto t = where[i] + q(y[where[i]]); while (t < y.size() && mine(y[t])) ++t;
                    if (t != where[i + q(x[i])]) { ++bad; std::printf("  WRONG JUMP: %s\n", it->path().string().c_str()); break; }
                }
            }
            if (kept < keep && files % 97 == 0) { std::ofstream(dir / it->path().filename(), std::ios::binary).write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size())); ++kept; }
        } catch (const std::exception& e) { ++bad; std::printf("  FAILED: %s: %s\n", it->path().string().c_str(), e.what()); }
    }
    std::printf("%zu files, %zu not readable, %zu functions probed, %zu jumps followed, %zu WRONG\n", files, broken, functions, jumps, bad);
    return bad != 0;
}
