// Ported from SkyLink upstream v1.7.0 ScriptStats (MIT, jarvann/SkryimMCM; their FEAT-150 / FEAT-268 / FEAT-280),
// Renamed to Conduit's namespace and CommonLib layout only.
#include "TaskQueue.h"
#include "ScriptStats.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <format>
#include <vector>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

// windows.h (pulled in through SKSE) defines GetObject as GetObjectA, which hides Variable::GetObject.
#ifdef GetObject
#undef GetObject
#endif

namespace Conduit::ScriptStats {

    namespace {
        using Stack = RE::BSScript::Stack;

        const char* StateName(Stack::State state) {
            switch (state) {
                case Stack::State::kRunning: return "running";
                case Stack::State::kFinished: return "finished";
                case Stack::State::kWaitingOnMemory: return "waitingOnMemory";
                case Stack::State::kWaitingOnLatentFunction: return "waitingOnLatentFunction";
                case Stack::State::kWaitingOnOtherStackForCall: return "waitingOnOtherStackForCall";
                case Stack::State::kWaitingOnOtherStackForReturn: return "waitingOnOtherStackForReturn";
                case Stack::State::kWaitingOnOtherStackForReturnNoPop: return "waitingOnOtherStackForReturnNoPop";
                case Stack::State::kRetryReturnNoPop: return "retryReturnNoPop";
                case Stack::State::kRetryCall: return "retryCall";
                default: return "unknown";
            }
        }

        std::string FrameName(const RE::BSScript::StackFrame* frame) {
            if (!frame) return "(no frame)";
            auto* fn = frame->owningFunction.get();
            if (!fn) return "(unknown function)";
            const char* type = fn->GetObjectTypeName().c_str();
            const char* name = fn->GetName().c_str();
            return std::string(type && type[0] ? type : "?") + "." + (name && name[0] ? name : "?");
        }

        std::string ScriptOf(const RE::BSScript::StackFrame* frame) {
            auto* fn = frame ? frame->owningFunction.get() : nullptr;
            const char* type = fn ? fn->GetObjectTypeName().c_str() : nullptr;
            return (type && type[0]) ? type : "?";
        }

        // FEAT-268: the plugin that defines the object a frame runs on (its "self"), and the last plugin that changed it when
        // that differs ("Fading of Followers.esp, last changed by Ducki_Follower.esp"): the overriding mod is often the
        // one behind a problem. GetFile(0) is the defining plugin, GetFile(-1) the last override.
        std::string Describe(const RE::TESForm* form) {
            auto* defined = form->GetFile(0);
            auto* last = form->GetFile(-1);
            if (!defined) return {};
            std::string text(defined->GetFilename());
            if (last && last != defined) text += ", last changed by " + std::string(last->GetFilename());
            return text;
        }

        std::string OwnerOf(const RE::BSScript::Variable& self);

        std::string OwnerPlugin(const RE::BSScript::StackFrame* frame) {
            return frame ? OwnerOf(frame->self) : std::string{};
        }

        std::string OwnerOf(const RE::BSScript::Variable& self) {
            auto obj = self.GetObject();
            if (!obj) return {};
            // A magic effect script runs on an active effect, not a form: trace it to its spell (or the effect's base form).
            if (auto* active = static_cast<RE::ActiveEffect*>(obj->Resolve(RE::ActiveEffect::VMTYPEID))) {
                const RE::TESForm* source = active->spell ? static_cast<const RE::TESForm*>(active->spell) : active->GetBaseObject();
                if (source) {
                    if (auto text = Describe(source); !text.empty()) return text;
                }
                return "(magic effect, source not found)";
            }
            const auto handle = obj->GetHandle();
            const auto formId = static_cast<RE::FormID>(handle & 0xFFFFFFFF);
            auto* form = formId ? RE::TESForm::LookupByID(formId) : nullptr;
            if (!form) {
                // OnEffectFinish and similar run after the effect is gone, so nothing is left to trace.
                const auto* type = obj->GetTypeInfo();
                const char* script = type ? type->GetName() : nullptr;
                return std::string("(owner gone") + (script && script[0] ? std::string(": ") + script : "") + ")";
            }
            if (auto text = Describe(form); !text.empty()) return text;
            return (formId >> 24) == 0xFF ? "(created in game)" : "";
        }

        // FEAT-268: the call a queued function message will make, as "Script.Function (queued)", plus its owner.
        std::pair<std::string, std::string> DescribeQuery(RE::BSScript::Internal::IFuncCallQuery* query) {
            if (!query) return {};
            RE::BSScript::Internal::IFuncCallQuery::CallType callType{};
            RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> type;
            RE::BSFixedString fn;
            RE::BSScript::Variable self;
            RE::BSScrapArray<RE::BSScript::Variable> args;
            if (!query->GetFunctionCallInfo(callType, type, fn, self, args)) return {};
            const char* t = type ? type->GetName() : nullptr;
            return {std::string(t && t[0] ? t : "?") + "." + (fn.c_str() && fn.c_str()[0] ? fn.c_str() : "?") + " (queued)", OwnerOf(self)};
        }

        // Every call waiting to start: the function message queue (and its overflow) and both suspend queues (and theirs).
        // A queued stack has no frames, so the call is the only place its function and object are known (FEAT-268).
        template <class F>
        std::pair<std::size_t, std::size_t> ForEachPendingCall(RE::BSScript::Internal::VirtualMachine* impl, F&& visit) {
            std::size_t messages = 0, suspended = 0;
            {
                // the function-message queue and its overflow were walked with no lock while VM threads can
                // push/pop them. funcQueueLock guards them; it is released before the suspend lock is taken (no nesting).
                RE::BSSpinLockGuard funcGuard(impl->funcQueueLock);
                for (auto* elem = impl->funcMsgQueue.head; elem && messages < 200000; elem = elem->next, ++messages) {
                    auto* msg = reinterpret_cast<RE::BSScript::Internal::FunctionMessage*>(elem->elem);
                    if (msg && msg->stack) visit(msg->stack.get(), msg->funcQuery.get());
                }
                for (auto& msg : impl->overflowFuncMsgs) {
                    if (++messages > 200000) break;
                    if (msg.stack) visit(msg.stack.get(), msg.funcQuery.get());
                }
            }
            // The retest found none of the ~11,000 queued stacks in the function message queue: stacks waiting to start (or
            // to resume) sit in the suspend queues instead, each with its call. Walk both ring buffers and their overflow arrays.
            RE::BSSpinLockGuard suspendGuard(impl->suspendQueueLock);
            auto walkRing = [&](const auto& queue) {
                constexpr std::uint32_t kSize = 128;
                const auto* entries = reinterpret_cast<const RE::BSScript::Internal::SuspendedStack*>(queue.queueBuffer);
                const auto count = std::min<std::uint32_t>(queue.numEntries, kSize);
                for (std::uint32_t i = 0; i < count; ++i) {
                    const auto& e = entries[(queue.popIdx + i) % kSize];
                    ++suspended;
                    if (e.stack) visit(e.stack.get(), e.funcCallQuery.get());
                }
            };
            walkRing(impl->suspendQueue1);
            walkRing(impl->suspendQueue2);
            for (const auto* arr : {&impl->overflowSuspendArray1, &impl->overflowSuspendArray2}) {
                for (const auto& e : *arr) {
                    if (++suspended > 200000) break;
                    if (e.stack) visit(e.stack.get(), e.funcCallQuery.get());
                }
            }
            return {messages, suspended};
        }

        json TopN(const std::map<std::string, int>& counts, int top) {
            std::vector<std::pair<std::string, int>> sorted(counts.begin(), counts.end());
            std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
                return a.second != b.second ? a.second > b.second : a.first < b.first;
            });
            json out = json::array();
            for (int i = 0; i < static_cast<int>(sorted.size()) && i < top; ++i) {
                out.push_back({{"name", sorted[i].first}, {"stacks", sorted[i].second}});
            }
            return out;
        }
    }

    json GetScriptStats(int top) {
        top = std::clamp(top, 1, 100);
        auto* vm = RE::SkyrimVM::GetSingleton();
        // The engine's only IVirtualMachine is Internal::VirtualMachine (its first base).
        auto* impl = vm ? static_cast<RE::BSScript::Internal::VirtualMachine*>(vm->impl.get()) : nullptr;
        if (!impl) return {{"error", "The Papyrus VM is not available yet"}};

        json result;
        result["overstressed"] = impl->overstressed;
        result["waitingFunctionMessages"] = impl->uiWaitingFunctionMessages;
        // scriptCount/arrayCount are only filled in while saving (they read 0 in play), so count
        // the live tables instead.
        {
            RE::BSSpinLockGuard guard(impl->attachedScriptsLock);
            result["objectsWithScripts"] = impl->attachedScripts.size();
        }
        {
            RE::BSSpinLockGuard guard(impl->arraysLock);
            result["arrays"] = impl->arrays.size();
        }
        result["frozenStacks"] = impl->frozenStacksCount;

        std::map<std::string, int> byState, byCurrentFunction, byScript, byEntryPoint;
        std::map<std::string, std::map<std::string, int>> entryOwners;
        std::size_t running = 0, latent = 0, queued = 0;
        // FEAT-268: pending function messages (the VM's queue and its overflow) hold the stack each call will run on and the
        // call itself; a queued stack has no frames, so this is where its name comes from (the Aniya flood: ~11,000 queued).
        std::unordered_map<const RE::BSScript::Stack*, std::pair<std::string, std::string>> queuedCalls;
        const auto [pendingMessages, suspendedWalked] = ForEachPendingCall(impl, [&](const RE::BSScript::Stack* stack, RE::BSScript::Internal::IFuncCallQuery* query) {
            queuedCalls[stack] = DescribeQuery(query);
        });
        std::size_t queuedNamed = 0;
        {
            RE::BSSpinLockGuard guard(impl->runningStacksLock);
            running = impl->allRunningStacks.size();
            latent = impl->waitingLatentReturns.size();
            // A count this large means the VM layout doesn't match this game version: don't walk it.
            if (running > 200000) {
                return {{"error", "Papyrus VM data doesn't look valid for this game version (stack count " + std::to_string(running) + ")"}};
            }
            for (const auto& entry : impl->allRunningStacks) {
                const auto* stack = entry.second.get();
                if (!stack) continue;
                ++byState[StateName(stack->state.get())];
                const auto* topFrame = stack->top;
                if (!topFrame) {
                    // FEAT-268: a queued stack has no frames yet (14,000 of them during the Aniya flood went unnamed). Its tasklet
                    // knows the call it will make. (The whole task runs inside the game-thread fault guard.)
                    ++queued;
                    std::string name = "(queued, function unknown)";
                    std::string owner;
                    if (auto it = queuedCalls.find(stack); it != queuedCalls.end() && !it->second.first.empty()) {
                        ++queuedNamed;
                        name = it->second.first;
                        owner = it->second.second;
                    } else if (auto* tasklet = stack->owningTasklet.get()) {
                        RE::BSScript::Internal::IFuncCallQuery::CallType callType{};
                        RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> type;
                        RE::BSFixedString fn;
                        RE::BSScript::Variable self;
                        RE::BSScrapArray<RE::BSScript::Variable> args;
                        if (tasklet->GetFunctionCallInfo(callType, type, fn, self, args)) {
                            const char* t = type ? type->GetName() : nullptr;
                            name = std::string(t && t[0] ? t : "?") + "." + (fn.c_str() && fn.c_str()[0] ? fn.c_str() : "?") + " (queued)";
                            owner = OwnerOf(self);
                        }
                    }
                    ++byEntryPoint[name];
                    if (!owner.empty()) ++entryOwners[name][owner];
                    continue;
                }
                ++byCurrentFunction[FrameName(topFrame)];
                // The bottom frame is where the call started: usually an event in the mod's own script.
                const auto* bottom = topFrame;
                std::set<std::string> scripts;
                for (int depth = 0; bottom && depth < 256; ++depth) {
                    scripts.insert(ScriptOf(bottom));
                    if (!bottom->previousFrame) break;
                    bottom = bottom->previousFrame;
                }
                const auto entry = FrameName(bottom);
                ++byEntryPoint[entry];
                if (auto owner = OwnerPlugin(bottom); !owner.empty()) ++entryOwners[entry][owner];
                for (const auto& s : scripts) ++byScript[s];
            }
        }

        result["runningStacks"] = running;
        result["queuedStacks"] = queued;
        // Diagnostics for naming queued stacks: how many entries each source had, and how many queued stacks matched one.
        result["queuedDiagnostics"] = {{"functionMessages", pendingMessages}, {"suspendedEntries", suspendedWalked},
                                       {"callsFound", queuedCalls.size()}, {"queuedNamed", queuedNamed}};
        result["waitingLatentReturns"] = latent;
        result["stacksByState"] = byState;
        result["topScripts"] = TopN(byScript, top);
        result["topEntryPoints"] = TopN(byEntryPoint, top);
        result["topCurrentFunctions"] = TopN(byCurrentFunction, top);
        // FEAT-268: the plugins that own the objects each entry point runs on (most common first).
        json owners = json::object();
        for (const auto& [entry, plugins] : entryOwners) {
            std::vector<std::pair<std::string, int>> sorted(plugins.begin(), plugins.end());
            std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            // FEAT-268: up to 5 by name, then the rest summed, so the counts add up (37 MCM menus each own one stack).
            json list = json::array();
            int rest = 0, restPlugins = 0;
            for (std::size_t i = 0; i < sorted.size(); ++i) {
                if (i < 5) list.push_back({{"plugin", sorted[i].first}, {"stacks", sorted[i].second}});
                else { rest += sorted[i].second; ++restPlugins; }
            }
            if (restPlugins > 0) list.push_back({{"plugin", std::format("{} more plugins", restPlugins)}, {"stacks", rest}});
            owners[entry] = list;
        }
        result["entryPointOwners"] = owners;
        result["note"] =
            "A snapshot. Stacks waiting on a latent function (Utility.Wait, RegisterForSingleUpdate loops) are normal in small numbers; "
            "hundreds of stacks from one script, a high waitingFunctionMessages count or overstressed=true point to that mod as the cause of script lag. "
            "topEntryPoints is where each call started (usually the mod's own event handler).";
        return result;
    }

    json FindStackObjects(const std::string& entry, int limit) {
        limit = std::clamp(limit, 1, 500);
        auto* vm = RE::SkyrimVM::GetSingleton();
        auto* impl = vm ? static_cast<RE::BSScript::Internal::VirtualMachine*>(vm->impl.get()) : nullptr;
        if (!impl) return {{"error", "The Papyrus VM is not available yet"}};

        // "Script.Function" matches that handler (queued or running); "Script" alone matches every handler of the script.
        auto lower = [](std::string s) { std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); }); return s; };
        std::string want = lower(entry);
        if (auto cut = want.find(" (queued)"); cut != std::string::npos) want.erase(cut);
        const bool scriptOnly = want.find('.') == std::string::npos;
        auto matches = [&](const std::string& name) {
            auto n = lower(name);
            if (auto cut = n.find(" (queued)"); cut != std::string::npos) n.erase(cut);
            return scriptOnly ? n.rfind(want + ".", 0) == 0 : n == want;
        };

        struct Found { std::string type; std::string owner; RE::FormID formId = 0; int running = 0; int queued = 0; };
        std::map<RE::VMHandle, Found> objects;
        auto note = [&](const RE::BSScript::Variable& self, bool queued) {
            auto obj = self.GetObject();
            if (!obj) return;
            auto& f = objects[obj->GetHandle()];
            if (f.type.empty()) {
                const auto* t = obj->GetTypeInfo();
                f.type = t && t->GetName() ? t->GetName() : "";
                f.owner = OwnerOf(self);
                f.formId = static_cast<RE::FormID>(obj->GetHandle() & 0xFFFFFFFF);
            }
            ++(queued ? f.queued : f.running);
        };

        ForEachPendingCall(impl, [&](const RE::BSScript::Stack*, RE::BSScript::Internal::IFuncCallQuery* query) {
            if (!query) return;
            RE::BSScript::Internal::IFuncCallQuery::CallType callType{};
            RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> type;
            RE::BSFixedString fn;
            RE::BSScript::Variable self;
            RE::BSScrapArray<RE::BSScript::Variable> args;
            if (!query->GetFunctionCallInfo(callType, type, fn, self, args)) return;
            const char* t = type ? type->GetName() : nullptr;
            if (matches(std::string(t ? t : "") + "." + (fn.c_str() ? fn.c_str() : ""))) note(self, true);
        });
        {
            RE::BSSpinLockGuard guard(impl->runningStacksLock);
            if (impl->allRunningStacks.size() > 200000) return {{"error", "Papyrus VM data doesn't look valid for this game version"}};
            for (const auto& item : impl->allRunningStacks) {
                const auto* stack = item.second.get();
                const auto* bottom = stack ? stack->top : nullptr;
                if (!bottom) continue;   // queued: counted from its call above
                for (int depth = 0; bottom->previousFrame && depth < 256; ++depth) bottom = bottom->previousFrame;
                if (matches(FrameName(bottom))) note(bottom->self, false);
            }
        }

        std::vector<std::pair<RE::VMHandle, Found>> sorted(objects.begin(), objects.end());
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.running + a.second.queued > b.second.running + b.second.queued; });
        json list = json::array();
        for (const auto& [handle, f] : sorted) {
            if (static_cast<int>(list.size()) >= limit) break;
            json o = {{"handle", std::format("{:016X}", handle)}, {"script", f.type}, {"owner", f.owner},
                      {"running", f.running}, {"queued", f.queued}};
            if (auto* form = f.formId ? RE::TESForm::LookupByID(f.formId) : nullptr) {
                o["formId"] = std::format("{:08X}", f.formId);
                o["formType"] = RE::FormTypeToString(form->GetFormType());
                const RE::TESForm* named = form;
                if (auto* ref = form->As<RE::TESObjectREFR>()) {
                    if (const char* n = ref->GetDisplayFullName(); n && n[0]) o["name"] = n;
                    if (auto* base = ref->GetBaseObject()) {
                        named = base;
                        o["baseFormId"] = std::format("{:08X}", base->GetFormID());
                        o["baseType"] = RE::FormTypeToString(base->GetFormType());
                    }
                }
                if (!o.contains("name")) { if (const char* n = named->GetName(); n && n[0]) o["name"] = n; }
                if (const char* e = named->GetFormEditorID(); e && e[0]) o["editorId"] = e;
            }
            list.push_back(std::move(o));
        }
        return {{"entry", entry}, {"objects", list}, {"objectCount", objects.size()}};
    }

    // FEAT-280 fix: StopRunaway's UnregisterForUpdate calls went through the script engine and timed out at 5 s each in game:
    // they queue behind the very pile-up they are meant to stop. The registrations are an array the VM keeps by object handle
    // (what UnregisterForUpdate edits); removing them here, on the game thread under the VM's own lock, stops the next
    // OnUpdate at once. Stacks already queued still run once.
    namespace {
        using Regs = RE::BSTArray<RE::BSTSmartPointer<RE::SkyrimVM::UpdateDataEvent>>;

        // (a defect upstream shares): the registrations are a binary MIN-HEAP on timeToSendEvent (the VM takes
        // index 0 when it is due). Erasing from the middle shifted the suffix and broke the heap, moving OTHER scripts'
        // update times; it also skipped the handle-policy ReleaseHandle the native unregister makes for each removed
        // registration. Keep the survivors, rebuild the heap, and return the removed handles for release.
        bool PruneHeap(Regs& regs, const std::set<RE::VMHandle>& wanted, int& removed, std::vector<RE::VMHandle>& released) {
            if (regs.size() > 500000) return false;   // layout doesn't match this game version: leave it alone
            std::vector<RE::BSTSmartPointer<RE::SkyrimVM::UpdateDataEvent>> keep;
            keep.reserve(regs.size());
            bool any = false;
            for (auto& r : regs) {
                if (r && wanted.contains(r->handle)) {
                    released.push_back(r->handle);
                    ++removed;
                    any = true;
                } else {
                    keep.push_back(r);
                }
            }
            if (!any) return true;   // untouched: the engine's own order stands
            std::make_heap(keep.begin(), keep.end(), [](const auto& a, const auto& b) {
                const std::uint32_t ta = a ? a->timeToSendEvent : 0u, tb = b ? b->timeToSendEvent : 0u;
                return ta > tb;   // min-heap: the earliest deadline at index 0
            });
            regs.clear();
            for (auto& r : keep) regs.push_back(r);
            return true;
        }

        // Outside the registration lock, as the native unregister releases after its match.
        void ReleaseHandles(const std::vector<RE::VMHandle>& handles) {
            auto* vm = RE::SkyrimVM::GetSingleton();
            auto* policy = vm && vm->impl ? vm->impl->GetObjectHandlePolicy() : nullptr;
            if (!policy) return;
            for (auto h : handles) policy->ReleaseHandle(h);
        }
    }

    json UnregisterUpdates(const std::vector<std::uint64_t>& handles, bool gameTime) {
        auto* vm = RE::SkyrimVM::GetSingleton();
        if (!vm) return {{"error", "The Papyrus VM is not available yet"}};
        auto& data = *vm;
        // no handle policy = no release for what we remove, so change nothing at all
        if (!vm->impl || !vm->impl->GetObjectHandlePolicy()) return {{"error", "The VM's handle policy is not available; nothing was changed."}};
        const std::set<RE::VMHandle> wanted(handles.begin(), handles.end());
        std::vector<RE::VMHandle> released;
        int removed = 0, removedGameTime = 0;
        std::size_t before = 0, beforeGameTime = 0;
        bool ok = true;
        {
            RE::BSSpinLockGuard guard(data.queuedOnUpdateEventLock);
            before = data.queuedOnUpdateEvents.size();
            beforeGameTime = data.queuedOnUpdateGameEvents.size();
            // both tables are size-checked BEFORE either is touched, so "nothing was changed" is true
            ok = before <= 500000 && (!gameTime || beforeGameTime <= 500000);
            if (ok) {
                PruneHeap(data.queuedOnUpdateEvents, wanted, removed, released);
                if (gameTime) PruneHeap(data.queuedOnUpdateGameEvents, wanted, removedGameTime, released);
            }
        }
        ReleaseHandles(released);
        if (!ok) return {{"error", "The VM's update registrations don't look valid for this game version; nothing was changed."}};
        json result = {{"registrationsBefore", before}, {"removed", removed}};
        if (gameTime) { result["gameTimeRegistrationsBefore"] = beforeGameTime; result["removedGameTime"] = removedGameTime; }
        return result;
    }

    // ---- block_updates, from upstream v1.7.0 HostCore.cpp (their host DLL; Conduit has one DLL, so it lives here) ----
    namespace {
        std::mutex g_blockMutex;
        std::set<std::uint64_t> g_blockedHandles;
        std::set<std::uint64_t> g_blockedGameTime;   // handles whose GAME-TIME registrations are pruned too
        std::atomic<bool> g_blockTaskQueued{ false };
        std::atomic<bool> g_blockThreadRunning{ false };
        std::atomic<std::uint64_t> g_blockRemoved{ 0 };
        std::uint64_t g_blockGeneration = 0;   // bumped by every clear, under g_blockMutex

        bool AnyBlocked() {
            std::scoped_lock lock(g_blockMutex);
            return !g_blockedHandles.empty();
        }

        // One pass on the game thread. It must NOT queue itself again: SKSE runs queued tasks until its queue is empty, so
        // a task that re-adds itself never lets the frame end (upstream saw the game freeze, memory climbing).
        void PruneBlockedUpdates() {
            std::set<RE::VMHandle> blocked, blockedGameTime;
            std::uint64_t generation = 0;
            {
                std::scoped_lock lock(g_blockMutex);
                blocked.insert(g_blockedHandles.begin(), g_blockedHandles.end());
                blockedGameTime.insert(g_blockedGameTime.begin(), g_blockedGameTime.end());
                generation = g_blockGeneration;
            }
            auto* vm = blocked.empty() ? nullptr : RE::SkyrimVM::GetSingleton();
            // no handle policy = no release for what we would remove, so skip the pass
            if (vm && vm->impl && vm->impl->GetObjectHandlePolicy()) {
                {
                    std::vector<RE::VMHandle> released;
                    int removed = 0;
                    {
                        RE::BSSpinLockGuard guard(vm->queuedOnUpdateEventLock);
                        // a clear that landed after the snapshot cancels this pass (stale selection)
                        {
                            std::scoped_lock lock(g_blockMutex);
                            if (g_blockGeneration != generation) { g_blockTaskQueued = false; return; }
                        }
                        // real-time always; game-time only for handles blocked with gameTime (StopRunaway's scope)
                        if (PruneHeap(vm->queuedOnUpdateEvents, blocked, removed, released) && !blockedGameTime.empty()) {
                            PruneHeap(vm->queuedOnUpdateGameEvents, blockedGameTime, removed, released);
                        }
                    }
                    ReleaseHandles(released);
                    g_blockRemoved += static_cast<std::uint64_t>(removed);
                }
            }
            g_blockTaskQueued = false;
        }

        // One thread queues one pass every 100 ms while anything is blocked, never more than one at a time. A script
        // re-registers one second ahead, so 100 ms catches every registration before it fires.
        void StartBlockThread() {
            if (g_blockThreadRunning.exchange(true)) return;
            std::thread([]() {
                while (AnyBlocked()) {
                    if (!g_blockTaskQueued.exchange(true)) {
                        TaskQueue::Post([]() { PruneBlockedUpdates(); });   // counted
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                g_blockThreadRunning = false;
                if (AnyBlocked()) StartBlockThread();   // a block added just as the thread was ending
            }).detach();
        }
    }

    json BlockUpdates(const json& params) {
        // parse OUTSIDE the mutex the game-thread pass waits on
        const bool clear = params.value("clear", false), gameTime = params.value("gameTime", false);
        std::vector<std::uint64_t> add;
        for (const auto& h : params.value("handles", json::array())) {
            try { add.push_back(std::stoull(h.get<std::string>(), nullptr, 16)); } catch (...) {}
        }
        std::size_t now = 0;
        {
            std::scoped_lock lock(g_blockMutex);
            if (clear) { g_blockedHandles.clear(); g_blockedGameTime.clear(); ++g_blockGeneration; }
            for (auto v : add) {
                g_blockedHandles.insert(v);
                if (gameTime) g_blockedGameTime.insert(v);
            }
            now = g_blockedHandles.size();
        }
        if (now > 0) StartBlockThread();
        return {{"blocked", now}, {"removedSoFar", g_blockRemoved.load()}};
    }

    // a block was meant to last until the next load, but nothing cleared it, so a save load kept pruning the
    // loaded game's registrations for old handles. EventSystem calls this on every finished load.
    void ClearBlocks() {
        std::scoped_lock lock(g_blockMutex);
        g_blockedHandles.clear();
        g_blockedGameTime.clear();
        ++g_blockGeneration;
    }

    // before the logic DLL unloads, its prune thread must be gone. A reload therefore lifts every
    // StopRunaway block (the new DLL starts with none), the same as a save load does.
    bool BlockThreadRunning() { return g_blockThreadRunning.load(); }
    bool StopBlockThread(int timeoutMs) {
        ClearBlocks();
        for (int waited = 0; g_blockThreadRunning.load() && waited < timeoutMs; waited += 20)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return !g_blockThreadRunning.load();
    }

}
