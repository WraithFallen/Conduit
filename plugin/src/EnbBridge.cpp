// read and change ENB's settings live through the SDK its d3d11.dll exports.
// HOST DLL ONLY: ENB gets a callback of ours and may call it for the life of the process, so it must sit in code that is
// never unloaded. Settings are written from that callback (at BeginFrame), as the ENBSeries SDK 1002 describes; an
// ENBParameter is 16 bytes of data, then size and type.
#include "EnbBridge.h"

#include <SKSE/SKSE.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <mutex>

namespace Conduit::EnbBridge {
    namespace {
        enum Type : std::int32_t { kNone = 0, kFloat, kInt, kHex, kBool, kColor3, kColor4, kVector3 };
        struct Param {
            unsigned char data[16]{};
            std::uint32_t size = 0;
            std::int32_t  type = kNone;
        };
        static_assert(sizeof(Param) == 0x18);
        constexpr int kBeginFrame = 2;

        using Get_t = std::int32_t (*)(const char*, const char*, const char*, Param*);
        using Set_t = std::int32_t (*)(const char*, const char*, const char*, const Param*);
        using Callback_t = void (*)(int);
        using SetCallback_t = void (*)(Callback_t);
        using Version_t = long (*)();

        Get_t g_get = nullptr;
        Set_t g_set = nullptr;
        long g_sdk = 0, g_version = 0;

        struct Key {
            std::string file, category, key;
            auto operator<=>(const Key&) const = default;
        };
        struct Change { Param original, wanted; };

        std::mutex g_mx;
        std::condition_variable g_cv;
        std::vector<std::pair<Key, Param>> g_queue;            // sets waiting for the next frame
        std::vector<std::int32_t> g_results;                   // their answers, in order
        bool g_pending = false;
        std::map<Key, Change> g_changes;                       // everything changed this session, with its first value
        std::uint64_t g_frames = 0;

        void OnEnb(int type) {
            if (type != kBeginFrame) return;
            std::lock_guard lk(g_mx);
            ++g_frames;
            if (!g_pending) return;
            g_results.clear();
            for (const auto& [k, p] : g_queue) g_results.push_back(g_set(k.file.c_str(), k.category.c_str(), k.key.c_str(), &p));
            g_queue.clear();
            g_pending = false;
            g_cv.notify_all();
        }

        // Looked up once, on the first call; the callback is registered then, so a game without ENB work never carries it.
        bool Ready(json& error) {
            static std::once_flag once;
            std::call_once(once, [] {
                for (const wchar_t* name : { L"d3d11.dll", L"d3d9.dll" }) {
                    const auto mod = REX::W32::GetModuleHandleW(name);
                    if (!mod || !REX::W32::GetProcAddress(mod, "ENBGetSDKVersion")) continue;
                    g_sdk = reinterpret_cast<Version_t>(REX::W32::GetProcAddress(mod, "ENBGetSDKVersion"))();
                    if (auto v = reinterpret_cast<Version_t>(REX::W32::GetProcAddress(mod, "ENBGetVersion"))) g_version = v();
                    const auto cb = reinterpret_cast<SetCallback_t>(REX::W32::GetProcAddress(mod, "ENBSetCallbackFunction"));
                    if (g_sdk < 1000 || g_sdk >= 2000 || !cb) return;   // the documented compatible range
                    g_set = reinterpret_cast<Set_t>(REX::W32::GetProcAddress(mod, "ENBSetParameter"));
                    g_get = reinterpret_cast<Get_t>(REX::W32::GetProcAddress(mod, "ENBGetParameter"));
                    if (g_get && g_set) cb(&OnEnb);
                    SKSE::log::info("ENB SDK {} (ENB {}) found; callback registered", g_sdk, g_version);
                    return;
                }
            });
            if (g_get && g_set) return true;
            error = {{"error", "ENB is not running, or its SDK is not one this knows"}, {"sdk", g_sdk}};
            return false;
        }

        json Value(const Param& p) {
            float f[4];
            std::int32_t i;
            std::memcpy(f, p.data, sizeof(f));
            std::memcpy(&i, p.data, sizeof(i));
            auto r = [](float v) { return std::round(static_cast<double>(v) * 1e5) / 1e5; };
            switch (p.type) {
                case kFloat: return r(f[0]);
                case kInt: case kHex: return i;
                case kBool: return i != 0;
                case kColor3: case kVector3: return { r(f[0]), r(f[1]), r(f[2]) };
                case kColor4: return { r(f[0]), r(f[1]), r(f[2]), r(f[3]) };
                default: return nullptr;
            }
        }

        const char* TypeName(int t) {
            static const char* n[] = { "none", "float", "int", "hex", "bool", "color3", "color4", "vector3" };
            return t >= 0 && t <= 7 ? n[t] : "unknown";
        }

        bool IsFloat(const json& v) {   // false for NaN, too large, and a nonzero number a float would turn into 0
            if (!v.is_number()) return false;
            const double d = v.get<double>();
            return std::fabs(d) <= std::numeric_limits<float>::max() && (d == 0.0 || static_cast<float>(d) != 0.0f);
        }

        // `like` is what ENB answers for this key now: the new value must be of the same kind
        bool Fill(const json& v, const Param& like, Param& out, std::string& why) {
            out = like;
            std::memset(out.data, 0, sizeof(out.data));
            const std::size_t n = like.type == kColor4 ? 4 : like.type == kColor3 || like.type == kVector3 ? 3 : 1;
            if (n > 1) {
                if (!v.is_array() || v.size() != n) { why = std::format("needs a list of {} numbers", n); return false; }
                for (std::size_t i = 0; i < n; ++i) {
                    if (!IsFloat(v[i])) { why = "holds a value that is not a number or does not fit a float"; return false; }
                    const float f = v[i].get<float>();
                    std::memcpy(out.data + 4 * i, &f, 4);
                }
                return true;
            }
            if (like.type == kFloat) {
                if (!IsFloat(v)) { why = "needs a number a float can hold"; return false; }
                const float f = v.get<float>();
                std::memcpy(out.data, &f, 4);
                return true;
            }
            if (like.type == kBool) {
                if (!v.is_boolean()) { why = "needs true or false"; return false; }
                const std::int32_t b = v.get<bool>() ? 1 : 0;
                std::memcpy(out.data, &b, 4);
                return true;
            }
            if (like.type == kInt || like.type == kHex) {
                if (!v.is_number_integer()) { why = "needs a whole number"; return false; }
                // hex keys may use all 32 bits; anything wider would be cut to another number on the way
                const bool fits = v.is_number_unsigned() ? v.get<std::uint64_t>() <= (like.type == kHex ? 0xFFFFFFFFull : 0x7FFFFFFFull)
                                                         : v.get<std::int64_t>() >= std::numeric_limits<std::int32_t>::min() && v.get<std::int64_t>() <= std::numeric_limits<std::int32_t>::max();
                if (!fits) { why = "is outside the 32-bit range"; return false; }
                const auto i = v.is_number_unsigned() ? static_cast<std::int32_t>(v.get<std::uint32_t>()) : v.get<std::int32_t>();
                std::memcpy(out.data, &i, 4);
                return true;
            }
            why = "is of a kind this cannot set";
            return false;
        }

        Key KeyOf(const json& i) { return { i.value("file", std::string("enbseries.ini")), i.value("category", std::string()), i.value("key", std::string()) }; }
        json Name(const Key& k) { return {{"file", k.file}, {"category", k.category}, {"key", k.key}}; }

        // Runs the sets at the next frame. Empty answer = no frame came (paused in the background, loading).
        std::vector<std::int32_t> Run(std::vector<std::pair<Key, Param>> todo) {
            std::unique_lock lk(g_mx);
            if (!g_cv.wait_for(lk, std::chrono::seconds(3), [] { return !g_pending; })) return {};
            g_queue = std::move(todo);
            g_pending = true;
            if (!g_cv.wait_for(lk, std::chrono::seconds(3), [] { return !g_pending; })) {
                g_queue.clear();   // nothing may run later behind the caller's back
                g_pending = false;
                return {};
            }
            return g_results;
        }
    }

    json Get(const json& items) {
        json err;
        if (!Ready(err)) return err;
        json out = json::array();
        for (const auto& i : items) {
            const auto k = KeyOf(i);
            Param p;
            json row = Name(k);
            if (g_get(k.file.c_str(), k.category.c_str(), k.key.c_str(), &p)) {
                row["value"] = Value(p);
                row["type"] = TypeName(p.type);
            } else row["missing"] = true;
            out.push_back(std::move(row));
        }
        return {{"settings", std::move(out)}, {"enbVersion", g_version}, {"sdk", g_sdk}};
    }

    json Set(const json& items) {
        json err;
        if (!Ready(err)) return err;
        std::vector<std::pair<Key, Param>> todo;
        std::vector<Param> before;
        for (const auto& i : items) {   // all checked before any is set
            const auto k = KeyOf(i);
            Param now, want;
            std::string why;
            if (!g_get(k.file.c_str(), k.category.c_str(), k.key.c_str(), &now))
                return {{"error", std::format("ENB has no setting [{}] {} in {}", k.category, k.key, k.file)}};
            if (!i.contains("value") || !Fill(i["value"], now, want, why))
                return {{"error", std::format("[{}] {} ({}) {}", k.category, k.key, TypeName(now.type), why.empty() ? "has no value" : why)}};
            todo.emplace_back(k, want);
            before.push_back(now);
        }
        if (todo.empty()) return {{"error", "nothing to set"}};
        const auto res = Run(todo);
        if (res.size() != todo.size()) return {{"error", "ENB drew no frame within 3 s (loading, or the game is stopped in the background); nothing was changed"}};
        json out = json::array();
        for (std::size_t n = 0; n < todo.size(); ++n) {
            const auto& [k, want] = todo[n];
            Param now;
            g_get(k.file.c_str(), k.category.c_str(), k.key.c_str(), &now);
            json row = Name(k);
            row["before"] = Value(before[n]);
            row["now"] = Value(now);
            if (!res[n]) row["refused"] = true;
            else {
                std::lock_guard lk(g_mx);
                g_changes.try_emplace(k, Change{ before[n], want }).first->second.wanted = want;
            }
            out.push_back(std::move(row));
        }
        return {{"settings", std::move(out)}};
    }

    json Changes() {
        json err;
        if (!Ready(err)) return err;
        std::map<Key, Change> copy;
        std::uint64_t frames;
        {
            std::lock_guard lk(g_mx);
            copy = g_changes;
            frames = g_frames;
        }
        json out = json::array();
        for (const auto& [k, c] : copy) {
            Param now;
            json row = Name(k);
            row["original"] = Value(c.original);
            row["wanted"] = Value(c.wanted);
            if (g_get(k.file.c_str(), k.category.c_str(), k.key.c_str(), &now) && Value(now) != Value(c.wanted))
                row["now"] = Value(now);   // ENB moved it since: a weather change or its editor
            out.push_back(std::move(row));
        }
        return {{"changes", std::move(out)}, {"framesSeen", frames}};
    }

    json Revert(const json& items) {
        json err;
        if (!Ready(err)) return err;
        std::vector<std::pair<Key, Param>> todo;
        {
            std::lock_guard lk(g_mx);
            if (items.empty()) for (const auto& [k, c] : g_changes) todo.emplace_back(k, c.original);
            for (const auto& i : items) {
                const auto it = g_changes.find(KeyOf(i));
                if (it == g_changes.end()) return {{"error", "not changed this session: " + i.dump()}};
                todo.emplace_back(it->first, it->second.original);
            }
        }
        if (todo.empty()) return {{"settings", json::array()}, {"note", "nothing was changed"}};
        const auto res = Run(todo);
        if (res.size() != todo.size()) return {{"error", "ENB drew no frame within 3 s; nothing was put back, try again"}};
        json out = json::array();
        for (std::size_t n = 0; n < todo.size(); ++n) {
            Param now;
            const auto& k = todo[n].first;
            g_get(k.file.c_str(), k.category.c_str(), k.key.c_str(), &now);
            json row = Name(k);
            row["now"] = Value(now);
            if (!res[n]) row["refused"] = true;
            else {
                std::lock_guard lk(g_mx);
                g_changes.erase(k);
            }
            out.push_back(std::move(row));
        }
        return {{"settings", std::move(out)}};
    }
}
