#include "TaskQueue.h"
#include "Clock.h"

#include <SKSE/SKSE.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>   // after every CommonLibSSE include

#include <atomic>
#include <chrono>
#include <format>
#include <stdexcept>
#include <string>

namespace Conduit {

    namespace {
        // ported from SkyLink upstream 72d46c5 (v1.2.1, their FEAT-220): a game-thread job that
        // touches a bad form or pointer comes back as an error instead of a crash to desktop. Only hardware faults
        // are caught; C++ exceptions pass through to the normal try/catch, and a stack overflow is left to crash,
        // since the game cannot safely continue after one.
        //
        // The trade-off: with /EHsc, destructors between the fault and this guard do not run, so anything the
        // faulting call held (memory, an engine lock) stays held. That is why the error says to save to a NEW slot.
        struct Fault {
            DWORD code = 0;
            void* address = nullptr;
        };

        std::atomic<std::uint32_t> g_faults{ 0 };

        int FaultFilter(EXCEPTION_POINTERS* info, Fault* out) {
            switch (info->ExceptionRecord->ExceptionCode) {
            case EXCEPTION_ACCESS_VIOLATION:
            case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
            case EXCEPTION_DATATYPE_MISALIGNMENT:
            case EXCEPTION_ILLEGAL_INSTRUCTION:
            case EXCEPTION_INT_DIVIDE_BY_ZERO:
            case EXCEPTION_PRIV_INSTRUCTION:
                out->code = info->ExceptionRecord->ExceptionCode;
                out->address = info->ExceptionRecord->ExceptionAddress;
                return EXCEPTION_EXECUTE_HANDLER;
            default:
                return EXCEPTION_CONTINUE_SEARCH;
            }
        }

        void Invoke(std::function<void()>* work) { (*work)(); }

        // No objects with destructors in this frame: MSVC does not allow them beside __try.
        bool CallGuarded(std::function<void()>* work, Fault* fault) {
            __try {
                Invoke(work);
                return true;
            } __except (FaultFilter(GetExceptionInformation(), fault)) {
                return false;
            }
        }

        std::string Describe(const Fault& fault) {
            const char* what = fault.code == EXCEPTION_ACCESS_VIOLATION   ? "access violation"
                             : fault.code == EXCEPTION_INT_DIVIDE_BY_ZERO  ? "divide by zero"
                             : fault.code == EXCEPTION_ILLEGAL_INSTRUCTION ? "illegal instruction"
                                                                            : "hardware exception";
            std::string where = std::format("{}", fault.address);
            HMODULE module = nullptr;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   static_cast<LPCSTR>(fault.address), &module) && module) {
                char path[MAX_PATH] = {};
                if (GetModuleFileNameA(module, path, MAX_PATH)) {
                    std::string name = path;
                    if (auto slash = name.find_last_of("\\/"); slash != std::string::npos) name.erase(0, slash + 1);
                    where = std::format("{}+0x{:X}", name,
                        reinterpret_cast<std::uintptr_t>(fault.address) - reinterpret_cast<std::uintptr_t>(module));
                }
            }
            return std::format("{} ({:08X}) at {}", what, static_cast<std::uint32_t>(fault.code), where);
        }

        // Runs work on this (game) thread. Returns an empty string, or the fault.
        std::string RunGuarded(std::function<void()>* work) {
            Fault fault;
            if (CallGuarded(work, &fault)) return {};
            g_faults.fetch_add(1);
            auto text = Describe(fault);
            SKSE::log::critical("Game-thread task crashed and was stopped: {}. The game may be unstable.", text);
            return text;
        }
    }

    std::uint64_t ProcessStart() {
        FILETIME a{}, b{}, c{}, d{};
        GetProcessTimes(GetCurrentProcess(), &a, &b, &c, &d);
        return (static_cast<std::uint64_t>(a.dwHighDateTime) << 32) | a.dwLowDateTime;
    }

    std::uint32_t TaskQueue::FaultCount() { return g_faults.load(); }

    TaskQueue::GameThreadSpan& TaskQueue::LastSpan() {
        thread_local GameThreadSpan span;
        return span;
    }

    namespace {
        std::atomic<int> g_liveTasks{0};
        struct LiveToken {
            LiveToken() { g_liveTasks.fetch_add(1, std::memory_order_acq_rel); }
            ~LiveToken() { g_liveTasks.fetch_sub(1, std::memory_order_acq_rel); }
        };
    }
    void TaskQueue::Post(std::function<void()> fn) {
        auto token = std::make_shared<LiveToken>();
        SKSE::GetTaskInterface()->AddTask([token, fn = std::move(fn)]() { fn(); });
    }
    int TaskQueue::LiveTasks() { return g_liveTasks.load(std::memory_order_acquire); }

    json TaskQueue::RunOnGameThread(std::function<json()> work, int timeoutMs) {
        auto promise = std::make_shared<std::promise<json>>();
        auto future = promise->get_future();
        auto span = std::make_shared<GameThreadSpan>();   // written on the game thread, read here after the future

        // Cancellation token: shared with the queued task and checked at task start.
        // Without it, a task that "fails" with a timeout (e.g. the caller gives up
        // during a loading screen, when the game thread is not pumping) would still
        // execute its work() later when the queue resumes — and the client's retry
        // would then run the SAME mutation twice. Setting this flag on timeout makes
        // the not-yet-started task skip its work entirely.
        auto cancelled = std::make_shared<std::atomic<bool>>(false);

        // Counted: a cancelled task still sits in the game's queue until it runs and returns.
        Post([promise, work = std::move(work), cancelled, span]() {
            if (cancelled->load(std::memory_order_acquire)) {
                // Caller already timed out and abandoned the future — do not run the work.
                return;
            }
            span->start = Clock::TickMs();
            try {
                json r;
                std::function<void()> body = [&]() { r = work(); };
                auto fault = RunGuarded(&body);
                span->done = Clock::TickMs();
                if (!fault.empty()) {
                    promise->set_exception(std::make_exception_ptr(std::runtime_error(
                        "The game crashed inside this request (" + fault + ") and Conduit stopped it. "
                        "The game may now be unstable: save to a NEW slot, then restart Skyrim.")));
                } else {
                    promise->set_value(std::move(r));   // set_value publishes span's writes to the waiting thread
                }
            } catch (...) {
                span->done = Clock::TickMs();
                try { promise->set_exception(std::current_exception()); } catch (...) {}
            }
        });

        auto status = future.wait_for(std::chrono::milliseconds(timeoutMs));
        if (status == std::future_status::timeout) {
            cancelled->store(true, std::memory_order_release);
            // GUARANTEE / LIMITATION: cancellation only prevents work that has NOT
            // YET STARTED when the timeout fires (the dominant case — a loading
            // screen where the game thread isn't pumping at all — is fully
            // prevented). Work already in-flight on the game thread runs to
            // completion regardless. So a timeout means "maybe ran", NOT
            // "definitely did not run": callers/clients must treat a timed-out
            // WRITE as possibly-applied and must not blindly retry it.
            // SkyLink upstream BUG-087 (MIT): without bAlwaysActive=1 the game stops when its window loses focus, and every
            // call times out; name that cause too.
            throw std::runtime_error("Game thread task timed out (work cancelled if not yet started): the game may be loading, "
                                     "paused, or its window in the background (without bAlwaysActive=1 under [General] in "
                                     "Skyrim.ini it stops when unfocused).");
        }

        LastSpan() = *span;     // safe: the future is ready, so the task finished writing span
        return future.get();
    }

}
