#include "Replayer.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>

#include "Clock.h"
#include "Recorder.h"
#include "TaskQueue.h"

#include <windows.h>   // after every CommonLibSSE include

namespace Conduit {

    namespace {
        constexpr double kPi = 3.14159265358979323846;
        constexpr float kStartRadius = 2048.0f;          // must stand within this of the first sample unless forced
        constexpr double kMaxCoord = 1.0e7;              // any real Skyrim coordinate is far inside this
        constexpr std::uintmax_t kMaxFileBytes = 256ull << 20;
        constexpr std::size_t kMaxSamples = 400000;      // 66 min at 10 ms
        constexpr std::size_t kMaxBuffer = 8u << 20;     // a failing output stops the replay at this backlog
        constexpr std::uint64_t kMaxStepMs = 100;        // one step never advances the clock further

        std::string Hex(RE::FormID a_id) { return std::format("{:08X}", a_id); }

        float LerpAngle(float a, float b, double t) {   // shortest way round, result in [0, 2pi)
            double d = std::fmod(static_cast<double>(b) - a, 2 * kPi);
            if (d > kPi) d -= 2 * kPi;
            if (d < -kPi) d += 2 * kPi;
            double r = std::fmod(a + d * t, 2 * kPi);
            if (r < 0) r += 2 * kPi;
            return static_cast<float>(r);
        }

        // a number we will hand to the engine as a float must be a finite JSON number well inside float range.
        bool Num(const json& a_v, double a_limit, float& a_out) {
            if (!a_v.is_number()) return false;
            const double d = a_v.get<double>();
            if (!std::isfinite(d) || std::fabs(d) > a_limit) return false;
            a_out = static_cast<float>(d);
            return true;
        }

        std::string Location(RE::PlayerCharacter* a_pc, std::string& a_cell) {
            a_cell = a_pc->GetParentCell() ? Hex(a_pc->GetParentCell()->GetFormID()) : "";
            return a_pc->GetWorldspace() ? Hex(a_pc->GetWorldspace()->GetFormID()) : "";
        }

        // Not ControlMap::ToggleControls / Is...ControlsEnabled: on 1.6 this CommonLib's fields after the context table are 8
        // bytes early, so those read and wrote the SIZE of the open-context list, and a replay never locked the
        // controls (found). Same steps as ToggleControls, at the right place.
        using Flag = RE::ControlMap::UEFlag;
        using Flags = SKSE::stl::enumeration<Flag, std::uint32_t>;
        Flags* Controls(RE::ControlMap* a_map) {
            return reinterpret_cast<Flags*>(reinterpret_cast<std::byte*>(a_map) + offsetof(RE::ControlMap, enabledControls) + Helpers::ControlMapShift());
        }
        void Toggle(RE::ControlMap* a_map, Flag a_flag, bool a_on) {
            auto* now = Controls(a_map);   // [0] enabled, [1] the copy kept while a menu or script has them stored
            const auto before = now[0];
            for (int i = 0; i < 2; ++i) {
                if (i && now[i].underlying() == static_cast<std::uint32_t>(Flag::kInvalid)) break;
                if (a_on) now[i].set(a_flag); else now[i].reset(a_flag);
            }
            RE::UserEventEnabled event{ now[0], before };   // the engine tells its input handlers the same way
            a_map->SendEvent(std::addressof(event));
        }

        // the stored copy is what a closing menu puts back, so it is restored on its own. A copy made during the
        // replay holds our two switched-off controls and gets what was enabled before it.
        void RestoreControls(RE::ControlMap* a_map, std::uint32_t a_enabled, std::uint32_t a_stored) {
            auto* now = Controls(a_map);
            const auto before = now[0];
            constexpr auto invalid = static_cast<std::uint32_t>(Flag::kInvalid);
            const std::uint32_t were[2]{ a_enabled, a_stored == invalid ? a_enabled : a_stored };
            for (int i = 0; i < 2; ++i) {
                if (i && now[i].underlying() == invalid) break;
                for (auto flag : { Flag::kMovement, Flag::kLooking })
                    if (were[i] & static_cast<std::uint32_t>(flag)) now[i].set(flag);
            }
            if (now[0].underlying() == before.underlying()) return;
            RE::UserEventEnabled event{ now[0], before };
            a_map->SendEvent(std::addressof(event));
        }
    }

    Replayer& Replayer::Get() {
        static Replayer r;
        return r;
    }

    Replayer::~Replayer() {
        // Process exit (the object is a function static, so this is the only time it dies): the game is ending, so
        // the controls do not matter and no game call is safe. Finish the file; the loop thread is detached because
        // the CRT may already have stopped it, and it touches nothing after _active goes false.
        _active.store(false);
        std::lock_guard f(_fileMutex);
        std::lock_guard lock(_mutex);
        if (_file) {
            _buffer += json{{"t", "footer"}, {"reason", "process exit"}, {"applied", _applied}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            DWORD w = 0;
            ::WriteFile(static_cast<HANDLE>(_file), _buffer.data(), static_cast<DWORD>(_buffer.size()), &w, nullptr);
            ::CloseHandle(static_cast<HANDLE>(_file));
            _file = nullptr;
        }
        if (_thread.joinable()) _thread.detach();
    }

    json Replayer::Start(const std::string& a_path, double a_speed, bool a_force, const std::string& a_mode,
                         const std::string& a_out) {
        if (a_mode != "pose" && a_mode != "input") return {{"error", "mode must be pose or input"}};
        const bool inputMode = a_mode == "input";
        if (inputMode && a_speed != 1.0) {   // the events carry recorded held times; scaling breaks them
            return {{"error", "input mode replays at speed 1 only (recorded held durations cannot be rescaled)"}};
        }
        std::vector<MenuEv> menus;
        std::lock_guard life(_lifecycle);
        if (_active.load()) {
            return {{"error", "already replaying " + _path}};
        }
        if (_thread.joinable()) _thread.join();
        // A recording running during a replay is allowed (R5 records replays); the header says so.

        // ── read the recording (pipe thread: file I/O stays off the game thread) ──
        std::error_code ec;
        const auto size = std::filesystem::file_size(std::filesystem::path(a_path), ec);
        if (ec) return {{"error", "cannot open " + a_path}};
        if (size > kMaxFileBytes) return {{"error", std::format("recording is {} bytes (limit {})", size, kMaxFileBytes)}};
        std::ifstream in(std::filesystem::path(a_path), std::ios::binary);
        if (!in) return {{"error", "cannot open " + a_path}};
        json header;
        std::vector<Pose> poses;
        std::vector<InputEv> rawInputs, inputs;
        std::string ws0, cell0, line, note = "whole recording";
        std::uint64_t tick0 = 0, prevTick = 0;
        std::size_t badLines = 0, badSamples = 0, dupTicks = 0;
        std::uint32_t src = 0;
        bool ended = false;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            json j = json::parse(line, nullptr, false);
            if (j.is_discarded() || !j.is_object()) { ++badLines; continue; }
            const std::string t = j.contains("t") && j["t"].is_string() ? j["t"].get<std::string>() : "";
            if (t == "header") {
                header = j;
                continue;
            }
            if (t == "e" && !ended && inputMode && j.contains("e") && j["e"].is_object()) {   // recorded menus
                const json& ev = j["e"];
                if (ev.value("event", "") == "menu" && ev.contains("data") && ev["data"].is_object() &&
                    ev["data"].contains("menu") && ev["data"]["menu"].is_string() && ev["data"].contains("opening") &&
                    ev["data"]["opening"].is_boolean() && ev.contains("tick") && ev["tick"].is_number_unsigned()) {
                    menus.push_back({static_cast<double>(ev["tick"].get<std::uint64_t>()),
                                     ev["data"]["menu"].get<std::string>(), ev["data"]["opening"].get<bool>()});
                }
                continue;
            }
            if (t == "i" && !ended && inputMode) {   // kept as recorded; placed on the segment clock below
                if (!j.contains("tick") || !j["tick"].is_number_unsigned() || !j.contains("type") ||
                    !j["type"].is_number_integer() || !j.contains("dev") || !j["dev"].is_number_integer()) {
                    ++badLines;
                    continue;
                }
                InputEv e;
                e.ms = static_cast<double>(j["tick"].get<std::uint64_t>());   // absolute for now
                e.dev = j["dev"].get<int>();
                e.type = j["type"].get<int>();
                float f = 0;
                if (j.contains("id") && j["id"].is_number_unsigned()) { e.id = j["id"].get<std::uint32_t>(); e.hasId = true; }
                if (j.contains("user") && j["user"].is_string()) e.user = j["user"].get<std::string>();
                if (j.contains("v") && Num(j["v"], 1.0e6, f)) e.v = f;
                if (j.contains("held") && Num(j["held"], 1.0e6, f)) e.held = f;
                if (j.contains("x") && Num(j["x"], 2.0, f)) e.x = f;
                if (j.contains("y") && Num(j["y"], 2.0, f)) e.y = f;
                if (j.contains("dx") && j["dx"].is_number_integer()) e.dx = std::clamp(j["dx"].get<std::int64_t>(), -100000ll, 100000ll);
                if (j.contains("dy") && j["dy"].is_number_integer()) e.dy = std::clamp(j["dy"].get<std::int64_t>(), -100000ll, 100000ll);
                rawInputs.push_back(std::move(e));
                if (rawInputs.size() > kMaxSamples * 4) return {{"error", "too many input events"}};
                continue;
            }
            if (t != "s" || ended) continue;
            const std::uint32_t idx = src++;
            Pose p;
            const json& pos = j.contains("pos") ? j["pos"] : json();
            const json& rot = j.contains("rot") ? j["rot"] : json();
            const bool shapeOk = pos.is_array() && pos.size() == 3 && rot.is_array() && rot.size() == 3 &&
                                 j.contains("tick") && j["tick"].is_number_unsigned();
            if (!shapeOk || !Num(pos[0], kMaxCoord, p.x) || !Num(pos[1], kMaxCoord, p.y) || !Num(pos[2], kMaxCoord, p.z) ||
                !Num(rot[0], 100.0, p.rx) || !Num(rot[2], 100.0, p.rz)) {
                ++badSamples;   // wrong type, nonfinite or out-of-range numbers never reach the engine
                continue;
            }
            const std::string ws = j.contains("ws") && j["ws"].is_string() ? j["ws"].get<std::string>() : "";
            const std::string cell = j.contains("cell") && j["cell"].is_string() ? j["cell"].get<std::string>() : "";
            if (ws.empty() && cell.empty()) { ++badSamples; continue; }   // no location, no pose write
            const std::uint64_t tick = j["tick"].get<std::uint64_t>();
            if (poses.empty()) {
                ws0 = ws;
                cell0 = cell;
                tick0 = prevTick = tick;
            } else {
                if (tick < prevTick) {   // the route is the file's order; a backwards tick is a broken file
                    return {{"error", std::format("sample {} goes back in time (tick {} after {})", idx, tick, prevTick)}};
                }
                if (tick == prevTick) { ++dupTicks; continue; }   // keep the first pose of a repeated tick
                const bool changed = ws0.empty() ? (cell != cell0 || !ws.empty()) : (ws != ws0);
                if (changed) {
                    note = std::format("stops at sample {}: {} changes there (a door/load cannot be replayed by moving "
                                       "the player; R4)", idx, ws0.empty() ? "the interior cell" : "the worldspace");
                    ended = true;   // nothing after the segment is kept
                    continue;
                }
                prevTick = tick;
            }
            p.ms = static_cast<double>(tick - tick0);
            p.fp = j.contains("fp") && j["fp"].is_boolean() ? (j["fp"].get<bool>() ? 1 : 0) : -1;
            p.src = idx;
            poses.push_back(p);
            if (poses.size() > kMaxSamples) return {{"error", std::format("more than {} samples", kMaxSamples)}};
        }
        if (!header.is_object() || !header.contains("format") || header["format"] != "vahlok-recording-1") {
            return {{"error", "not a vahlok-recording-1 file (no header line with that format)"}};
        }
        if (poses.empty()) return {{"error", "the recording has no usable pose samples"}, {"badSamples", badSamples}};
        std::size_t inputsOutside = 0;
        for (auto& e : rawInputs) {   // only inputs inside the replayed segment, on its clock, in file order
            const double ms = e.ms - static_cast<double>(tick0);
            if (ms < 0 || ms > poses.back().ms) { ++inputsOutside; continue; }
            if (!inputs.empty() && ms < inputs.back().ms) {
                return {{"error", std::format("input {} goes back in time", inputs.size())}};
            }
            e.ms = ms;
            inputs.push_back(std::move(e));
        }
        if (inputMode && inputs.empty()) return {{"error", "input mode: no input events inside the replayed segment"}};
        std::vector<MenuEv> segMenus;
        for (auto& m : menus) {   // the menu timeline on the segment clock; the order is the recording's
            const double ms = m.ms - static_cast<double>(tick0);
            if (ms >= 0 && ms <= poses.back().ms) segMenus.push_back({ms, m.menu, m.open});
        }
        const std::string wantGame = header.contains("game") && header["game"].is_string() ? header["game"].get<std::string>() : "";
        const std::string wantLo = header.contains("loadOrderHashFnv1a64") && header["loadOrderHashFnv1a64"].is_string()
                                       ? header["loadOrderHashFnv1a64"].get<std::string>() : "";

        // ── preflight (game thread). Everything is captured BY VALUE and nothing is changed here, so a task that runs
        // after this call has timed out reads no dead stack and takes no controls. ──
        const Pose first = poses.front();
        json pre = TaskQueue::RunOnGameThread([first, ws0, cell0, wantGame, wantLo, a_force]() -> json {
            auto* pc = RE::PlayerCharacter::GetSingleton();
            if (!pc || !pc->Is3DLoaded()) return {{"error", "no loaded player (load a save first)"}};
            if (auto* ui = RE::UI::GetSingleton(); ui && ui->GameIsPaused()) {
                return {{"error", "the game is paused (close menus first)"}};
            }
            std::uint32_t mods = 0;
            const std::string lo = std::format("{:016X}", Recorder::LoadOrderHash(mods));
            const std::string game = REL::Module::get().version().string();
            json warn = json::array();
            if (game != wantGame) warn.push_back("game version " + game + " != recorded " + wantGame);
            if (lo != wantLo) warn.push_back("load order hash " + lo + " != recorded " + wantLo);
            if (!warn.empty() && !a_force) return {{"error", "recording does not match this game"}, {"mismatch", warn}};
            std::string cell;
            const std::string ws = Location(pc, cell);
            if (ws != ws0 || (ws0.empty() && cell != cell0)) {
                return {{"error", std::format("player is in ws '{}' cell '{}', the replay starts in ws '{}' cell '{}' "
                                              "(load the entry save first; R4 automates this)", ws, cell, ws0, cell0)}};
            }
            const auto p = pc->GetPosition();
            const double d = std::sqrt(double(p.x - first.x) * (p.x - first.x) + double(p.y - first.y) * (p.y - first.y) +
                                       double(p.z - first.z) * (p.z - first.z));
            if (d > kStartRadius && !a_force) {
                return {{"error", std::format("player is {:.0f} units from the replay's first pose (limit {:.0f}); "
                                              "stand at the start or pass force", d, kStartRadius)}};
            }
            return {{"ok", true}, {"startDistance", d}, {"warnings", warn}};
        }, 3000);
        if (pre.contains("error")) return pre;

        // ── output file beside the recording ──
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count();
        std::filesystem::path outPath = std::filesystem::path(a_path).replace_extension("").string() +
                                        std::format(".replay-{}.jsonl", ms);
        if (!a_out.empty()) {   // the runner names a file inside its own pack
            outPath = std::filesystem::path(a_out);
            std::error_code dec;
            std::filesystem::create_directories(outPath.parent_path(), dec);
        }
        HANDLE h = ::CreateFileW(outPath.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {   // nothing was taken yet, so nothing to give back
            return {{"error", std::format("cannot create {} (error {})", outPath.string(), ::GetLastError())}};
        }
        json hdr = {{"t", "header"}, {"format", "vahlok-replay-1"}, {"mode", a_mode}, {"recording", a_path},
                    {"inputs", inputs.size()}, {"inputsOutsideSegment", inputsOutside},
                    {"speed", a_speed}, {"forced", a_force}, {"warnings", pre["warnings"]}, {"segment", note},
                    {"samples", poses.size()}, {"durationMs", poses.back().ms}, {"startDistance", pre["startDistance"]},
                    {"badLines", badLines}, {"badSamples", badSamples}, {"duplicateTicks", dupTicks},
                    {"maxStepMs", kMaxStepMs}, {"tick", Clock::TickMs()}, {"wall", Clock::WallMs()},
                    {"recordingActive", Recorder::Get().Active()}};
        const std::uint64_t session = _session.fetch_add(1) + 1;
        {
            std::lock_guard lock(_mutex);
            _poses = std::move(poses);
            _inputs = std::move(inputs);
            _inCursor = 0;
            _held.clear();
            _releasedAtEnd = 0;
            _menus = std::move(segMenus);
            _menuCursor = 0;
            _menuState.clear();
            _errTime = 0;
            _inputMode = inputMode;
            _snapped = false;
            _sentInputs = _droppedInputs = 0;
            _cursor = 0;
            _playMs = 0;
            _speed = a_speed;
            _lastTick = 0;
            _heldMs = _mixedMs = _stretchedMs = _applied = 0;
            _lastPaused = false;
            _haveWant = false;
            _errSum = _errMax = 0;
            _lastFp = -1;
            _controlsTaken = false;
            _ws = ws0;
            _cell = cell0;
            _path = a_path;
            _outPath = outPath.string();
            _segmentNote = note;
            _stopReason.clear();
            _pendingReason.clear();
            _writeError.clear();
            _file = h;
            _buffer = hdr.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        }
        _pending.store(0);
        _stopRequested.store(false);
        _active.store(true, std::memory_order_release);
        _thread = std::thread(&Replayer::Loop, this, session);
        return {{"replaying", true}, {"out", outPath.string()}, {"header", hdr}};
    }

    // Callers hold _mutex (Apply). The loop thread performs the stop itself: no detached thread outlives anything.
    void Replayer::RequestStop(const char* a_reason) {
        if (!_stopRequested.exchange(true)) _pendingReason = a_reason;
    }

    void Replayer::Loop(std::uint64_t a_session) {
        std::uint64_t lastFlush = Clock::TickMs();
        while (_active.load(std::memory_order_acquire) && _session.load() == a_session) {
            if (_stopRequested.load()) {
                std::string reason;
                {
                    std::lock_guard lock(_mutex);
                    reason = _pendingReason;
                }
                // Not Stop(): a concurrent replay_stop holds _lifecycle while joining THIS thread, so taking
                // _lifecycle here would deadlock. Whoever flips _active first finalizes; Start joins us first.
                if (_active.exchange(false)) Finalize(reason);
                return;
            }
            if (_pending.load() < 1) {   // one step in flight at most: a stalled game thread queues nothing more
                _pending.fetch_add(1);
                SKSE::GetTaskInterface()->AddTask([this, a_session]() { Apply(a_session); });
            }
            if (Clock::TickMs() - lastFlush >= 500) {
                Flush();
                lastFlush = Clock::TickMs();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    }

    void Replayer::Apply(std::uint64_t a_session) {
        _pending.fetch_sub(1);
        if (_session.load() != a_session || !_active.load(std::memory_order_acquire) || _stopRequested.load()) return;
        auto* pc = RE::PlayerCharacter::GetSingleton();
        const bool paused = RE::UI::GetSingleton() && RE::UI::GetSingleton()->GameIsPaused();
        std::lock_guard lock(_mutex);
        if (_session.load() != a_session || !_file) return;
        if (!pc || !pc->Is3DLoaded()) {
            RequestStop("player not loaded");
            return;
        }
        std::string cell;
        const std::string ws = Location(pc, cell);
        if (ws != _ws || (_ws.empty() && cell != _cell)) {   // never write a pose into another location
            RequestStop("player left the replay's worldspace/cell");
            return;
        }
        if (!_controlsTaken && !_inputMode) {   // only a live session takes the controls, on its first step
            auto* cm = RE::ControlMap::GetSingleton();
            if (cm) {
                for (int i = 0; i < 2; ++i) _controlsWere[i] = Controls(cm)[i].underlying();
                Toggle(cm, Flag::kMovement, false);
                Toggle(cm, Flag::kLooking, false);
                _controlsTaken = true;
            }
        }
        const std::uint64_t now = Clock::TickMs();
        std::uint64_t dt = _lastTick ? now - _lastTick : 0;
        const bool wasPaused = _lastPaused;
        _lastTick = now;
        _lastPaused = paused;
        if (!_inputMode && (paused || wasPaused)) {   // (input mode: the recorded inputs drive the menus): an interval with a pause at either end is held, and a mixed one is counted
            if (paused && wasPaused) _heldMs += dt; else _mixedMs += dt;
            if (paused) return;
            dt = 0;
        }
        if (dt > kMaxStepMs) {   // a stall stretches the route rather than skipping samples
            _stretchedMs += dt - kMaxStepMs;
            dt = kMaxStepMs;
        }
        const double step = static_cast<double>(dt) * _speed;   // the replay-clock time this step's err stands for
        _playMs += step;
        while (_cursor + 1 < _poses.size() && _poses[_cursor + 1].ms <= _playMs) ++_cursor;
        const Pose& a = _poses[_cursor];
        const bool last = _cursor + 1 >= _poses.size();
        Pose p = a;
        if (!last) {
            const Pose& b = _poses[_cursor + 1];
            const double span = b.ms - a.ms;
            const double t = span > 0 ? std::clamp((_playMs - a.ms) / span, 0.0, 1.0) : 0.0;
            p.x = static_cast<float>(a.x + (b.x - a.x) * t);
            p.y = static_cast<float>(a.y + (b.y - a.y) * t);
            p.z = static_cast<float>(a.z + (b.z - a.z) * t);
            p.rx = static_cast<float>(a.rx + (b.rx - a.rx) * t);   // pitch: small range, linear
            p.rz = LerpAngle(a.rz, b.rz, t);
        }
        // Where the engine actually held the player since the previous step (gravity, collision, the character
        // controller), read BEFORE this step's write: the per-step error R5 compares between runs.
        const auto got = pc->GetPosition();
        const float grx = pc->data.angle.x, grz = pc->data.angle.z;
        double err = -1;
        if (_inputMode) {
            // the pose is the GAME's doing; "want" is where the original run was at this moment, so err is the
            // replay's divergence from the recording. Snap once to the first pose so both runs start together.
            if (!_snapped) {
                const Pose& f = _poses.front();
                pc->SetPosition(RE::NiPoint3{f.x, f.y, f.z}, true);
                pc->SetRotationX(f.rx);
                pc->SetRotationZ(f.rz);
                if (f.fp != -1) {
                    if (auto* cam = RE::PlayerCamera::GetSingleton()) f.fp ? cam->ForceFirstPerson() : cam->ForceThirdPerson();
                }
                _snapped = true;
            } else {
                err = std::sqrt(double(got.x - p.x) * (got.x - p.x) + double(got.y - p.y) * (got.y - p.y) +
                                double(got.z - p.z) * (got.z - p.z));
                _errSum += err * step;
                _errTime += step;
                _errMax = std::max(_errMax, err);
            }
            // the recorded menu timeline must match the live UI before more input is sent. A menu that changed
            // state in the recording more than 1.5 s ago and differs live means the replay has diverged: later
            // inputs would land in the wrong place (a menu click becoming an attack), so stop instead.
            while (_menuCursor < _menus.size() && _menus[_menuCursor].ms <= _playMs) {
                const MenuEv& m = _menus[_menuCursor++];
                _menuState[m.menu] = {m.open, m.ms};
            }
            if (auto* ui = RE::UI::GetSingleton()) {
                for (const auto& [name, st] : _menuState) {
                    if (_playMs - st.second < 1500.0) continue;
                    const bool live = ui->IsMenuOpen(name);
                    if (live != st.first) {
                        RequestStop(st.first ? "menu state diverged: a menu open in the recording is closed live"
                                             : "menu state diverged: a menu closed in the recording is open live");
                        _buffer += json{{"t", "menu-divergence"}, {"ms", _playMs}, {"menu", name},
                                        {"recordedOpen", st.first}, {"liveOpen", live}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
                        return;
                    }
                }
            }
            SendInputs(_playMs);
            ++_applied;
            json row = {{"t", "r"}, {"ms", _playMs}, {"i", _cursor}, {"src", a.src}, {"tick", now},
                        {"wall", Clock::WallMs()}, {"want", {p.x, p.y, p.z, p.rx, p.rz}},
                        {"got", {got.x, got.y, got.z, grx, grz}}, {"sent", _sentInputs}, {"paused", paused}};
            if (err >= 0) row["err"] = err;
            _buffer += row.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            if (_buffer.size() > kMaxBuffer) {
                RequestStop("output backlog over 8 MB (writes failing)");
            } else if (last && _playMs >= a.ms && _inCursor >= _inputs.size()) {   // every input sent first
                RequestStop("end of recording");
            }
            return;
        }
        if (_haveWant) {
            err = std::sqrt(double(got.x - _want[0]) * (got.x - _want[0]) + double(got.y - _want[1]) * (got.y - _want[1]) +
                            double(got.z - _want[2]) * (got.z - _want[2]));
            _errSum += err * step;
            _errTime += step;
            _errMax = std::max(_errMax, err);
        }
        pc->SetPosition(RE::NiPoint3{p.x, p.y, p.z}, true);
        pc->SetRotationX(p.rx);
        pc->SetRotationZ(p.rz);
        if (p.fp != -1 && p.fp != _lastFp) {
            if (auto* cam = RE::PlayerCamera::GetSingleton()) {
                p.fp ? cam->ForceFirstPerson() : cam->ForceThirdPerson();
            }
            _lastFp = p.fp;
        }
        _want[0] = p.x; _want[1] = p.y; _want[2] = p.z; _want[3] = p.rx; _want[4] = p.rz;
        _haveWant = true;
        ++_applied;
        json row = {{"t", "r"}, {"ms", _playMs}, {"i", _cursor}, {"src", a.src}, {"tick", now}, {"wall", Clock::WallMs()},
                    {"want", {p.x, p.y, p.z, p.rx, p.rz}}, {"got", {got.x, got.y, got.z, grx, grz}}};
        if (err >= 0) row["err"] = err;
        _buffer += row.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        if (_buffer.size() > kMaxBuffer) {   // the writer is failing; stop rather than grow without bound
            RequestStop("output backlog over 8 MB (writes failing)");
        } else if (last && _playMs >= a.ms) {
            RequestStop("end of recording");
        }
    }

    // build recorded inputs as ONE InputEvent chain and send it through the engine's own input event source, the
    // way a device poll does, so PlayerControls / MenuControls / every other sink see it. Every event is built here in
    // the engine allocator with a null check BEFORE it is touched (CommonLib's ButtonEvent::Create memsets
    // first), and freed after the synchronous dispatch. Unknown event types are counted as dropped, never guessed.
    namespace {
        template <class T>
        T* NewEvent(RE::INPUT_DEVICE a_dev, RE::INPUT_EVENT_TYPE a_type, std::uintptr_t a_vtbl) {
            auto* e = RE::malloc<T>(sizeof(T));
            if (!e || !a_vtbl) {
                if (e) RE::free(e);
                return nullptr;
            }
            std::memset(reinterpret_cast<void*>(e), 0, sizeof(T));
            reinterpret_cast<std::uintptr_t*>(e)[0] = a_vtbl;
            e->device = a_dev;
            e->eventType = a_type;
            return e;
        }

        RE::InputEvent* Build(const Replayer::InputEv& e) {
            const auto dev = static_cast<RE::INPUT_DEVICE>(e.dev);
            switch (static_cast<RE::INPUT_EVENT_TYPE>(e.type)) {
                case RE::INPUT_EVENT_TYPE::kButton: {
                    auto* b = NewEvent<RE::ButtonEvent>(dev, RE::INPUT_EVENT_TYPE::kButton, RE::VTABLE_ButtonEvent[0].address());
                    if (b) {
                        b->userEvent = e.user.c_str();
                        b->idCode = e.id;
                        b->value = e.v;
                        b->heldDownSecs = e.held;
                    }
                    return b;
                }
                case RE::INPUT_EVENT_TYPE::kMouseMove: {
                    auto* m = NewEvent<RE::MouseMoveEvent>(dev, RE::INPUT_EVENT_TYPE::kMouseMove,
                                                           RE::VTABLE_MouseMoveEvent[0].address());
                    if (m) {
                        // recorded values when the recording has them (R1 after R3); otherwise the engine's names
                        m->userEvent = e.user.empty() ? "Look" : e.user.c_str();
                        m->idCode = e.hasId ? e.id : 0xA;
                        m->mouseInputX = e.dx;
                        m->mouseInputY = e.dy;
                    }
                    return m;
                }
                case RE::INPUT_EVENT_TYPE::kThumbstick: {
                    auto* s = NewEvent<RE::ThumbstickEvent>(dev, RE::INPUT_EVENT_TYPE::kThumbstick,
                                                            RE::VTABLE_ThumbstickEvent[0].address());
                    if (s) {
                        s->idCode = e.id;
                        s->userEvent = !e.user.empty() ? e.user.c_str()
                                       : e.id == RE::ThumbstickEvent::InputType::kLeftThumbstick ? "Move" : "Look";
                        s->xValue = e.x;
                        s->yValue = e.y;
                    }
                    return s;
                }
                default:
                    return nullptr;
            }
        }

        // Game thread. Sends a_list[0..n) as one chain; returns how many were sent (the rest dropped).
        std::size_t Dispatch(const Replayer::InputEv* a_list, std::size_t a_n) {
            RE::InputEvent* head = nullptr;
            RE::InputEvent** tail = &head;
            std::size_t built = 0;
            for (std::size_t i = 0; i < a_n; ++i) {
                RE::InputEvent* ev = Build(a_list[i]);
                if (!ev) continue;
                *tail = ev;
                tail = &ev->next;
                ++built;
            }
            if (!head) return 0;
            auto* mgr = RE::BSInputDeviceManager::GetSingleton();
            if (mgr) mgr->SendEvent(&head);
            for (RE::InputEvent* e = head; e;) {
                RE::InputEvent* next = e->next;
                if (auto* id = e->AsIDEvent()) id->userEvent.~BSFixedString();   // release the string refs we took
                RE::free(e);
                e = next;
            }
            return mgr ? built : 0;
        }
    }

    void Replayer::SendInputs(double a_toMs) {
        std::size_t start = _inCursor;
        while (_inCursor < _inputs.size() && _inputs[_inCursor].ms <= a_toMs && _inCursor - start < 256) {
            const InputEv& e = _inputs[_inCursor++];
            if (e.type == static_cast<int>(RE::INPUT_EVENT_TYPE::kButton)) {   // what is down now, to release at the end
                const auto key = std::make_pair(e.dev, e.id);
                if (e.v > 0) _held[key] = e; else _held.erase(key);
            }
        }
        const std::size_t n = _inCursor - start;
        if (!n) return;
        const std::size_t sent = Dispatch(_inputs.data() + start, n);
        _sentInputs += sent;
        _droppedInputs += n - sent;
    }

    // release every button the replay left down, on the game thread, after the replay has stopped.
    void Replayer::ReleaseHeldLocked() {
        if (_held.empty()) return;
        std::vector<InputEv> up;
        for (auto& [k, e] : _held) {
            InputEv r = e;
            r.v = 0.0f;
            r.held = std::max(e.held, 0.001f);   // a release reports a held time > 0 (IsUp)
            up.push_back(std::move(r));
        }
        _releasedAtEnd = up.size();
        _held.clear();
        SKSE::GetTaskInterface()->AddTask([up]() { Dispatch(up.data(), up.size()); });
    }

    // take the buffer under _mutex, write it under _fileMutex only, so Apply never waits on WriteFile.
    void Replayer::Flush() {
        std::lock_guard f(_fileMutex);
        std::string out;
        HANDLE h = nullptr;
        {
            std::lock_guard lock(_mutex);
            out.swap(_buffer);
            h = static_cast<HANDLE>(_file);
        }
        if (out.empty() || !h) return;
        DWORD w = 0;
        const BOOL ok = ::WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &w, nullptr);
        if (!ok || w < out.size()) {
            std::lock_guard lock(_mutex);
            _writeError = std::format("WriteFile failed (error {}): {} of {} bytes", ::GetLastError(), w, out.size());
            _buffer.insert(0, out.substr(w));   // keep what did not land, ahead of newer rows
        }
    }

    json Replayer::Stop(const std::string& a_reason) {
        std::lock_guard life(_lifecycle);
        if (!_active.exchange(false)) {
            std::lock_guard lock(_mutex);
            return {{"replaying", false}, {"note", "not replaying"}, {"lastStop", _stopReason}};
        }
        if (_thread.joinable() && _thread.get_id() != std::this_thread::get_id()) _thread.join();
        return Finalize(a_reason);
    }

    json Replayer::Finalize(const std::string& a_reason) {
        json footer;
        {
            std::lock_guard lock(_mutex);
            _stopReason = a_reason;
            if (_controlsTaken) {
                // give back only what we took, and only if it is still the way we left it (disabled). If anything
                // re-enabled a control meanwhile, that state stands. A second disable by someone else while ours was
                // active cannot be told apart from ours; ControlMap has no owner, and this is reported, not guessed.
                SKSE::GetTaskInterface()->AddTask([enabled = _controlsWere[0], stored = _controlsWere[1]]() {
                    if (auto* cm = RE::ControlMap::GetSingleton()) RestoreControls(cm, enabled, stored);
                });
                _controlsTaken = false;
            }
            if (_inputMode) ReleaseHeldLocked();   // nothing the replay pressed stays down
            const double mean = _errTime > 0 ? _errSum / _errTime : 0.0;   // time-weighted
            footer = {{"t", "footer"}, {"reason", a_reason}, {"applied", _applied}, {"heldMs", _heldMs},
                      {"mixedPauseMs", _mixedMs}, {"stretchedMs", _stretchedMs}, {"playedMs", _playMs},
                      {"lastIndex", _cursor}, {"lastSrc", _poses.empty() ? 0u : _poses[_cursor].src},
                      {"errMeanTimeWeighted", mean}, {"errMax", _errMax}, {"inputsSent", _sentInputs},
                      {"inputsDropped", _droppedInputs}, {"inputsLeft", _inputs.size() - _inCursor},
                      {"releasedAtEnd", _releasedAtEnd}, {"tick", Clock::TickMs()}, {"wall", Clock::WallMs()}};
            _buffer += footer.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        }
        Flush();
        json out = footer;
        {
            std::lock_guard f(_fileMutex);
            std::lock_guard lock(_mutex);
            if (_file) {
                ::CloseHandle(static_cast<HANDLE>(_file));
                _file = nullptr;
            }
            out["replaying"] = false;
            out["out"] = _outPath;
            out["segment"] = _segmentNote;
            if (!_writeError.empty()) {
                out["writeError"] = _writeError;
                out["unwrittenBytes"] = _buffer.size();
            }
            _poses.clear();
            _buffer.clear();
        }
        return out;
    }

    json Replayer::Status() const {
        std::lock_guard lock(_mutex);
        json s = {{"replaying", _active.load()}, {"recording", _path}, {"out", _outPath}, {"applied", _applied},
                  {"playedMs", _playMs}, {"heldMs", _heldMs}, {"stretchedMs", _stretchedMs}, {"index", _cursor},
                  {"samples", _poses.size()}, {"errMax", _errMax}, {"segment", _segmentNote}, {"lastStop", _stopReason}};
        if (!_writeError.empty()) s["writeError"] = _writeError;
        return s;
    }

}
