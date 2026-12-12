#include "Recorder.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <chrono>
#include <filesystem>
#include <format>

#include "Clock.h"

#include <windows.h>   // after every CommonLibSSE include

namespace Conduit {

    namespace {
        std::string Hex(RE::FormID a_id) { return std::format("{:08X}", a_id); }

        // FNV-1a over the loaded plugin names in load order: a replay refuses when this differs.
        std::uint64_t LoadOrderHashImpl(std::uint32_t& a_count) {
            std::uint64_t h = 14695981039346656037ull;   // FNV-1a 64 offset basis
            a_count = 0;
            if (auto* dh = RE::TESDataHandler::GetSingleton()) {
                for (auto* f : dh->files) {
                    if (!f) continue;
                    for (char c : f->GetFilename()) {
                        h ^= static_cast<unsigned char>(c);
                        h *= 1099511628211ull;
                    }
                    h ^= 0xFF;
                    h *= 1099511628211ull;
                    ++a_count;
                }
            }
            return h;
        }

        json Pose(RE::PlayerCharacter* a_pc) {
            const auto p = a_pc->GetPosition();
            json j = {{"pos", {p.x, p.y, p.z}}, {"rot", {a_pc->data.angle.x, a_pc->data.angle.y, a_pc->data.angle.z}}};
            if (auto* cell = a_pc->GetParentCell()) {
                j["cell"] = Hex(cell->GetFormID());
            }
            if (auto* ws = a_pc->GetWorldspace()) {
                j["ws"] = Hex(ws->GetFormID());
            }
            if (auto* cam = RE::PlayerCamera::GetSingleton()) {
                j["fp"] = cam->IsInFirstPerson();
                if (cam->currentState) {
                    j["cam"] = static_cast<int>(cam->currentState->id);
                }
            }
            return j;
        }

        class InputSink : public RE::BSTEventSink<RE::InputEvent*> {
        public:
            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_events, RE::BSTEventSource<RE::InputEvent*>*) override {
                auto& rec = Recorder::Get();
                if (!rec.Active() || !a_events) return RE::BSEventNotifyControl::kContinue;
                for (auto* e = *a_events; e; e = e->next) {
                    json j = {{"t", "i"}, {"tick", Clock::TickMs()}, {"wall", Clock::WallMs()},
                              {"dev", static_cast<int>(e->GetDevice())}, {"type", static_cast<int>(e->GetEventType())}};
                    if (auto* b = e->AsButtonEvent()) {
                        j["id"] = b->GetIDCode();
                        j["user"] = b->QUserEvent().c_str();
                        j["v"] = b->Value();
                        j["held"] = b->HeldDuration();
                    } else if (auto* m = e->AsMouseMoveEvent()) {
                        j["id"] = m->GetIDCode();             // R3 replays these exactly instead of guessing
                        j["user"] = m->QUserEvent().c_str();
                        j["dx"] = m->mouseInputX;
                        j["dy"] = m->mouseInputY;
                    } else if (auto* s = e->AsThumbstickEvent()) {
                        j["id"] = s->GetIDCode();
                        j["user"] = s->QUserEvent().c_str();
                        j["x"] = s->xValue;
                        j["y"] = s->yValue;
                    } else {
                        continue;   // char / device-connect events carry nothing a replay needs
                    }
                    rec.OnEvent(j);
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };
        InputSink g_inputSink;
    }

    std::uint64_t Recorder::LoadOrderHash(std::uint32_t& a_count) { return LoadOrderHashImpl(a_count); }

    Recorder& Recorder::Get() {
        static Recorder r;
        return r;
    }

    Recorder::~Recorder() {
        // Process exit with a recording live: finish the file without joining (the CRT may already have stopped
        // other threads), then detach so no joinable std::thread is destroyed (that calls std::terminate).
        _active.store(false);
        {
            std::lock_guard lock(_mutex);
            _open = false;
            if (_file) {
                _buffer += json{{"t", "footer"}, {"reason", "process exit"}, {"samples", _samples}, {"inputs", _inputs},
                                {"events", _events}, {"dropped", _dropped}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
                std::string out;
                out.swap(_buffer);
                FlushLocked(out);
                ::CloseHandle(static_cast<HANDLE>(_file));
                _file = nullptr;
            }
        }
        if (_sampler.joinable()) _sampler.detach();
        if (_writer.joinable()) _writer.detach();
    }

    void Recorder::RegisterInputSink() {
        if (auto* mgr = RE::BSInputDeviceManager::GetSingleton()) {
            mgr->AddEventSink<RE::InputEvent*>(&g_inputSink);
        }
    }

    json Recorder::Start(const std::string& a_path, int a_intervalMs, int a_maxMinutes, const std::string& a_entrySave) {
        std::lock_guard life(_lifecycle);
        if (_active.load()) {
            return {{"error", "already recording to " + _path}};
        }
        if (_sampler.joinable()) _sampler.join();   // a previous session (its Stop already ended these loops)
        if (_writer.joinable()) _writer.join();
        std::filesystem::path path = a_path;
        if (path.empty()) {
            auto dir = SKSE::log::log_directory();
            if (!dir) return {{"error", "no SKSE log directory"}};
            const auto now = std::chrono::system_clock::now();
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
            path = *dir / "Vahlok_Recordings" /                 // milliseconds in the name
                   std::format("rec-{:%Y%m%d-%H%M%S}-{:03}.jsonl", std::chrono::floor<std::chrono::seconds>(now), ms);
        }
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        auto* pc = RE::PlayerCharacter::GetSingleton();
        if (!pc || !pc->Is3DLoaded()) {
            return {{"error", "no loaded player (load a save first)"}};
        }
        HANDLE h = ::CreateFileW(path.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return {{"error", std::format("cannot create {} (exists? error {})", path.string(), ::GetLastError())}};
        }
        std::uint32_t mods = 0;
        const std::uint64_t lo = LoadOrderHash(mods);
        json header = {{"t", "header"}, {"format", "vahlok-recording-1"}, {"tick", Clock::TickMs()},
                       {"wall", Clock::WallMs()}, {"intervalMs", a_intervalMs},
                       {"game", REL::Module::get().version().string()}, {"loadOrderHashFnv1a64", std::format("{:016X}", lo)},
                       {"plugins", mods}, {"entry", Pose(pc)},
                       // the save to restore before a replay; the caller names it (R4 drives the load itself and
                       // fills this in); null means the recording cannot be scene-coupled to a save yet
                       {"entrySave", a_entrySave.empty() ? json(nullptr) : json(a_entrySave)}};
        {   // which LAUNCH this recording belongs to. The process start time is a Windows FILETIME, the same
            // clock as skse64_loader.log's launch stamp that sessions can be split by (0.9 s apart in practice)
            FILETIME created{}, exited{}, kernel{}, user{};
            header["launch"] = {{"pid", ::GetCurrentProcessId()}};
            if (::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel, &user)) {
                header["launch"]["processStartFiletime"] =
                    std::format("{:08X}{:08X}", created.dwHighDateTime, created.dwLowDateTime);
            }
        }
        if (auto* cal = RE::Calendar::GetSingleton()) {
            header["gameDays"] = cal->GetDaysPassed();
            header["gameHour"] = cal->GetHour();          // the hour itself, not a proxy
            header["timescale"] = cal->GetTimescale();
        }
        if (auto* sky = RE::Sky::GetSingleton(); sky && sky->currentWeather) {
            header["weather"] = Hex(sky->currentWeather->GetFormID());
        }
        const std::uint64_t session = _session.fetch_add(1) + 1;
        {
            std::lock_guard lock(_mutex);
            _file = h;
            _open = true;
            _path = path.string();
            _buffer = header.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
            _samples = _inputs = _events = _bytes = _unwritten = _dropped = 0;
            _stopReason.clear();
            _writeError.clear();
            _intervalMs = a_intervalMs;
            _startTick = Clock::TickMs();
            _deadlineTick = _startTick + static_cast<std::uint64_t>(a_maxMinutes) * 60000ull;
        }
        _pending.store(0);
        _active.store(true, std::memory_order_release);
        _writer = std::thread(&Recorder::WriterLoop, this);
        _sampler = std::thread(&Recorder::SamplerLoop, this, session);
        return {{"recording", true}, {"path", _path}, {"intervalMs", a_intervalMs}, {"maxMinutes", a_maxMinutes},
                {"header", header}};
    }

    void Recorder::RequestStop(const char* a_reason) {
        std::string reason = a_reason;
        std::thread([this, reason]() { Stop(reason); }).detach();
    }

    void Recorder::SamplerLoop(std::uint64_t a_session) {
        while (_active.load(std::memory_order_acquire) && _session.load() == a_session) {
            if (Clock::TickMs() >= _deadlineTick) {          // the deadline does not need the game thread
                RequestStop("limit reached (maxMinutes)");
                return;
            }
            if (_pending.load() < 4) {                        // never pile up tasks while the game is stalled
                _pending.fetch_add(1);
                SKSE::GetTaskInterface()->AddTask([this, a_session]() { Sample(a_session); });
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(_intervalMs));
        }
    }

    void Recorder::Sample(std::uint64_t a_session) {
        _pending.fetch_sub(1);
        if (_session.load() != a_session || !_active.load(std::memory_order_acquire)) return;
        auto* pc = RE::PlayerCharacter::GetSingleton();
        if (!pc) return;
        json s = Pose(pc);
        s["t"] = "s";
        if (auto* ui = RE::UI::GetSingleton()) {
            s["paused"] = ui->GameIsPaused();
        }
        std::lock_guard lock(_mutex);
        if (!_open || _session.load() != a_session) return;  // closed sessions accept nothing
        s["tick"] = Clock::TickMs();                          // samples stamped under the append lock
        s["wall"] = Clock::WallMs();
        std::string line = s.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        if (!Room(line.size())) {
            ++_dropped;
            return;
        }
        ++_samples;
        _buffer += line;
    }

    namespace {
        // for every FormID-valued field of an event, the DEFINING plugin (first source file) and the
        // WINNING record's plugin (last source file), kept separate. Recording only: the live ring is unchanged.
        json Owners(const json& a_data) {
            json out = json::object();
            if (!a_data.is_object()) return out;
            for (auto& [k, v] : a_data.items()) {
                if (!v.is_string() || (k.find("Id") == std::string::npos && k.find("id") == std::string::npos)) continue;
                const std::string s = v.get<std::string>();
                if (s.size() < 3 || s.size() > 10) continue;
                char* end = nullptr;
                const auto id = static_cast<RE::FormID>(std::strtoul(s.c_str(), &end, 16));
                if (!end || *end || id == 0) continue;
                auto* form = RE::TESForm::LookupByID(id);
                if (!form) continue;
                auto* def = form->GetFile(0);
                auto* win = form->GetFile(-1);
                out[k] = {{"defining", def ? json(std::string(def->GetFilename())) : json(nullptr)},
                          {"winning", win ? json(std::string(win->GetFilename())) : json(nullptr)}};
            }
            return out;
        }
    }

    json Recorder::OwnersFor(const json& a_data) { return Owners(a_data); }

    void Recorder::OnEvent(const json& a_event) {
        if (!_active.load(std::memory_order_acquire)) return;
        const bool input = a_event.value("t", "") == "i";
        OnEventWithOwners(a_event, input ? json::object() : Owners(a_event.value("data", json::object())));
    }

    void Recorder::OnEventWithOwners(const json& a_event, json owners) {
        if (!_active.load(std::memory_order_acquire)) return;
        const bool input = a_event.value("t", "") == "i";
        std::lock_guard lock(_mutex);
        if (!_open) return;
        json rec = input ? a_event : json{{"t", "e"}, {"e", a_event}};
        if (!owners.empty()) rec["owners"] = std::move(owners);
        std::string line = rec.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        if (!Room(line.size())) {                             // strict, every loss counted
            ++_dropped;
            return;
        }
        ++(input ? _inputs : _events);
        _buffer += line;
    }

    bool Recorder::FlushLocked(std::string& a_out) {
        HANDLE h = static_cast<HANDLE>(_file);
        if (a_out.empty() || !h || h == INVALID_HANDLE_VALUE) return true;
        DWORD w = 0;
        const BOOL ok = ::WriteFile(h, a_out.data(), static_cast<DWORD>(a_out.size()), &w, nullptr);
        _bytes += w;
        if (!ok || w < a_out.size()) {                        // keep what did not land, and say so
            _writeError = std::format("WriteFile failed (error {}): {} of {} bytes written", ::GetLastError(), w,
                                      a_out.size());
            _buffer.insert(0, a_out.substr(w));
            return false;
        }
        return true;
    }

    void Recorder::WriterLoop() {
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::lock_guard lock(_mutex);
            std::string out;
            out.swap(_buffer);
            FlushLocked(out);
            if (!_open) return;                               // Stop has closed the session: final flush done
        }
    }

    json Recorder::Stop(const std::string& a_reason) {
        std::lock_guard life(_lifecycle);
        if (!_active.exchange(false)) {
            return {{"recording", false}, {"note", "not recording"}};
        }
        if (_sampler.joinable() && _sampler.get_id() != std::this_thread::get_id()) _sampler.join();
        {
            std::lock_guard lock(_mutex);
            _open = false;                                    // from here no callback can append
            _stopReason = a_reason;
            _buffer += json{{"t", "footer"}, {"tick", Clock::TickMs()}, {"wall", Clock::WallMs()}, {"reason", a_reason},
                            {"samples", _samples}, {"inputs", _inputs}, {"events", _events}, {"dropped", _dropped}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        }
        if (_writer.joinable() && _writer.get_id() != std::this_thread::get_id()) _writer.join();
        std::lock_guard lock(_mutex);
        std::string rest;
        rest.swap(_buffer);
        FlushLocked(rest);                                    // anything the writer could not land
        _unwritten = _buffer.size();
        if (_file) {
            ::CloseHandle(static_cast<HANDLE>(_file));
            _file = nullptr;
        }
        json out = {{"recording", false}, {"path", _path}, {"reason", a_reason}, {"samples", _samples},
                    {"inputs", _inputs}, {"events", _events}, {"bytes", _bytes}, {"dropped", _dropped},
                    {"durationMs", Clock::TickMs() - _startTick}};
        if (!_writeError.empty()) {
            out["writeError"] = _writeError;
            out["unwrittenBytes"] = _unwritten;
        }
        _buffer.clear();
        return out;
    }

    json Recorder::Status() const {
        std::lock_guard lock(_mutex);
        json s = {{"recording", _active.load()}, {"path", _path}, {"samples", _samples}, {"inputs", _inputs},
                  {"events", _events}, {"bytes", _bytes}, {"dropped", _dropped}, {"pendingBytes", _buffer.size()},
                  {"lastStop", _stopReason}};
        if (!_writeError.empty()) s["writeError"] = _writeError;
        return s;
    }

}
