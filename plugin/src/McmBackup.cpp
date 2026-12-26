#include "McmBackup.h"

#include <SKSE/SKSE.h>

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// A backup is a folder: files\ (the copy), backup.json (when, which launch, state). Restoring moves nothing out of existence: what
// it replaces goes to replaced\, a file that is new since the backup goes to added\. A backup of an earlier launch is only
// restored on request (older=true), because real play may have changed settings since. Every restore attempt keeps what it
// replaces in a folder of its own (replaced, replaced-2, ...): one that was cut off left a half-written file behind, and the
// next try used to save that over the good copy.
// Under MO2 a write to an existing file goes to the mod that supplies it. MCM Helper's own writes go the same way.

namespace Conduit { std::uint64_t ProcessStart(); }   // TaskQueue.cpp

namespace Conduit::McmBackup {
    namespace fs = std::filesystem;
    namespace {
        std::mutex g_lock;
        const fs::path kSettings = L"Data\\MCM\\Settings";

        fs::path Home() {
            wchar_t buffer[MAX_PATH]{};
            const auto n = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, MAX_PATH);
            return n && n < MAX_PATH ? fs::path(buffer) / L"Vahlok" / L"mcm-backup" : fs::path{};
        }

        std::string Read(const fs::path& p) {
            std::ifstream f(p, std::ios::binary);
            if (!f) throw std::runtime_error("cannot read " + p.string());
            return { std::istreambuf_iterator<char>(f), {} };
        }

        void Write(const fs::path& p, const std::string& bytes) {
            fs::create_directories(p.parent_path());
            {
                std::ofstream f(p, std::ios::binary | std::ios::trunc);
                f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                f.flush();
                if (!f) throw std::runtime_error("cannot write " + p.string());
            }
            if (Read(p) != bytes) throw std::runtime_error("the written file reads back different: " + p.string());
        }

        // Windows keeps the ini it wrote last in memory; this writes it out and forgets it
        void ForgetIni(const fs::path& p) { WritePrivateProfileStringW(nullptr, nullptr, nullptr, fs::absolute(p).c_str()); }

        // Paths stay as text. fs::relative resolves them, and under MO2 a file of the one virtual folder then turns out to live in
        // some mod: the first version made "..\\..\\..\\mods\\..." of it and wrote copies outside the backup.
        fs::path Below(const fs::path& root, const std::string& rel) {
            const fs::path p(std::u8string(rel.begin(), rel.end()));
            if (rel.empty() || p.has_root_path()) throw std::runtime_error("not a path inside the folder: " + rel);
            for (const auto& part : p) if (part == L"..") throw std::runtime_error("not a path inside the folder: " + rel);
            return root / p;
        }

        // Windows does not tell x.ini from X.ini: a renamed file is the same file, not a missing and a new one
        struct NoCase { bool operator()(const std::string& a, const std::string& b) const { return _stricmp(a.c_str(), b.c_str()) < 0; } };
        using Files = std::map<std::string, std::string, NoCase>;   // path below the folder (utf-8) -> bytes
        Files Load(const fs::path& root, bool live) {
            Files out;
            std::error_code none;
            if (!fs::exists(root, none)) {
                if (none) throw std::runtime_error("cannot look into " + root.string() + ": " + none.message());
                return out;
            }
            for (const auto& e : fs::recursive_directory_iterator(root)) {
                if (!e.is_regular_file()) continue;
                if (live) ForgetIni(e.path());
                const auto text = e.path().lexically_relative(root).u8string();
                const std::string rel(text.begin(), text.end());
                Below(root, rel);   // throws when it is not below
                out[rel] = Read(e.path());
            }
            return out;
        }

        struct Backup { fs::path dir; json info; };

        void Save(const Backup& b) {   // written beside and swapped in, so it is never half there
            Write(b.dir / "backup.new", b.info.dump(1));
            fs::rename(b.dir / "backup.new", b.dir / "backup.json");
        }

        std::string Numbered(const fs::path& dir, std::string_view name, int n) { return (dir / (n > 1 ? std::format("{}-{}", name, n) : std::string(name))).string(); }

        Files Saved(const Backup& b) {   // the copy, checked for being whole
            auto files = Load(b.dir / "files", false);
            if (const auto want = b.info.value("files", std::size_t{ 0 }); files.size() != want)
                throw std::runtime_error(std::format("the backup in {} has {} files, not {}: nothing was changed", b.dir.string(), files.size(), want));
            return files;
        }

        std::vector<Backup> All() {   // newest first
            std::vector<Backup> out;
            std::error_code none;
            const auto home = Home();
            if (home.empty() || !fs::exists(home, none)) return out;
            for (const auto& e : fs::directory_iterator(home)) {
                if (!e.is_directory() || !fs::exists(e.path() / "backup.json", none)) continue;
                auto info = json::parse(Read(e.path() / "backup.json"), nullptr, false);
                if (info.is_object()) out.push_back({ e.path(), std::move(info) });
            }
            std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.dir.filename() > b.dir.filename(); });
            return out;
        }

        std::optional<Backup> Open(bool thisLaunch) {
            for (auto& b : All())
                if (b.info.value("state", std::string()) == "open" && (b.info.value("launch", std::uint64_t{ 0 }) == ProcessStart()) == thisLaunch) return b;
            return std::nullopt;
        }

        Backup Make() {
            const auto home = Home();
            if (home.empty()) throw std::runtime_error("no LOCALAPPDATA folder");
            const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
            std::tm t{};
            localtime_s(&t, &now);
            Backup b{ home / std::format("{:04}{:02}{:02}-{:02}{:02}{:02}", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec), {} };
            const auto files = Load(kSettings, true);
            fs::create_directories(home);
            const std::string base = b.dir.string();
            for (int n = 2; !fs::create_directory(b.dir); ++n) b.dir = std::format("{}-{}", base, n);   // never into an older backup's folder
            for (const auto& [rel, bytes] : files) Write(Below(b.dir / "files", rel), bytes);
            b.info = {{"state", "open"}, {"launch", ProcessStart()}, {"made", std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec)},
                      {"files", files.size()}};
            Save(b);
            return b;
        }

        struct Diff { std::vector<std::string> changed, added, gone; bool any() const { return !changed.empty() || !added.empty() || !gone.empty(); } };
        Diff Compare(const Files& then, const Files& now) {
            Diff d;
            for (const auto& [rel, bytes] : then) {
                const auto it = now.find(rel);
                if (it == now.end()) d.gone.push_back(rel);
                else if (it->second != bytes) d.changed.push_back(rel);
            }
            for (const auto& [rel, bytes] : now) if (!then.contains(rel)) d.added.push_back(rel);
            return d;
        }

        json Describe(const Backup& b, const Diff& d) {
            return {{"made", b.info["made"]}, {"thisLaunch", b.info.value("launch", std::uint64_t{ 0 }) == ProcessStart()}, {"files", b.info["files"]},
                    {"folder", b.dir.string()}, {"changed", d.changed}, {"added", d.added}, {"missing", d.gone}};
        }
    }

    json Run(const std::string& action, bool older) {
        std::lock_guard lock(g_lock);
        try {
            if (action == "backup") {
                if (auto b = Open(true)) return {{"alreadyHave", Describe(*b, Compare(Load(b->dir / "files", false), Load(kSettings, true)))}};
                auto b = Make();
                return {{"made", Describe(b, {})}};
            }
            auto now = Open(true);
            auto before = Open(false);
            if (action == "status") {
                json out = {{"backup", nullptr}};
                const auto live = Load(kSettings, true);
                out["settingsFiles"] = live.size();
                if (now) out["backup"] = Describe(*now, Compare(Load(now->dir / "files", false), live));
                if (before)
                    if (const auto d = Compare(Load(before->dir / "files", false), live); d.any()) {
                        out["earlierLaunch"] = Describe(*before, d);
                        out["note"] = "an earlier launch ended without a restore or keep; settings may have been changed on purpose since";
                    }
                return out;
            }
            auto& pick = older ? before : now;
            if (action != "restore" && action != "keep") return {{"error", "action must be status, backup, restore or keep"}};
            if (!pick) return {{"error", older ? "No open backup from an earlier launch" : "No open backup from this launch (older=true takes one from an earlier launch)"}};
            if (action == "keep") {
                pick->info["state"] = "kept";
                Save(*pick);
                return {{"kept", true}, {"made", pick->info["made"]}};
            }
            const auto then = Saved(*pick), live = Load(kSettings, true);
            const auto d = Compare(then, live);
            // first every byte that is about to go is safe, then the folder is changed
            int attempt = 1;
            while (fs::exists(Numbered(pick->dir, "replaced", attempt)) || fs::exists(Numbered(pick->dir, "added", attempt))) ++attempt;
            for (const auto& rel : d.changed) Write(Below(Numbered(pick->dir, "replaced", attempt), rel), live.at(rel));
            for (const auto& rel : d.added) Write(Below(Numbered(pick->dir, "added", attempt), rel), live.at(rel));
            for (const auto* list : { &d.changed, &d.gone })
                for (const auto& rel : *list) {
                    Write(Below(kSettings, rel), then.at(rel));
                    ForgetIni(Below(kSettings, rel));
                }
            for (const auto& rel : d.added) fs::remove(Below(kSettings, rel));
            const auto left = Compare(then, Load(kSettings, true));
            json out = Describe(*pick, d);
            out["restored"] = !left.any();
            if (left.any()) return {{"error", "Some settings files did not go back: " + json(left.changed).dump() + json(left.added).dump() + json(left.gone).dump()}};
            pick->info["state"] = "restored";
            Save(*pick);
            out["note"] = "the files are back; the running game still uses the changed values until it is restarted";
            return out;
        } catch (const std::exception& e) {
            return {{"error", std::string("MCM settings: ") + e.what()}};
        }
    }

    json Ensure() {
        std::lock_guard lock(g_lock);
        try {
            if (Open(true)) return json::object();
            auto b = Make();
            SKSE::log::info("MCM settings backed up to {}", b.dir.string());
            return {{"madeBackup", b.info["made"]}};
        } catch (const std::exception& e) {
            return {{"error", std::string("The MCM settings could not be backed up, so nothing was pressed: ") + e.what()}};
        }
    }
}
