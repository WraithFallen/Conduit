// miin_guard_telemetry.hpp — shared ABI between a reader plugin and crash-guard
// plugins (writers). Cross-DLL bridge for Miin Module 3 "guard-cave
// telemetry": a named shared-memory section holds one counter slot per guard; each
// guard's xbyak cave does `lock inc qword[&slot.fireCount]` on its fire (dangling-
// detected) branch — the BGSWaterCollisionCrashFix "DANGLING" counter, generalized.
// Miin Module 3 maps the section READ-ONLY and dumps the per-guard counts at crash.
//
// Header-only, self-contained (Win32 + std ints only), included by BOTH Miin and the
// guard plugins. The writer (`claimSlot`) is FAIL-SAFE: on any mapping failure it
// returns a pointer to a process-local static qword, so the cave's `inc` ALWAYS
// targets valid memory and can never crash the guard it instruments.
#pragma once
#include <Windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace miin::telemetry {

inline constexpr std::uint32_t kMagic    = 0x4E49494DU;          // 'MIIN' (LE)
inline constexpr std::uint32_t kVersion  = 1;
inline constexpr std::uint32_t kMaxSlots = 16;
inline constexpr std::size_t   kNameLen  = 32;
inline constexpr wchar_t       kSectionName[] = L"Local\\MiinGuardTelemetry_v1";

// One 64-byte cache-line per guard. `fireCount` is `lock inc`'d by the cave (asm);
// read as a plain u64 by Miin. READ CONTRACT: all fields are naturally
// aligned 64-bit words, so x64 loads/stores of them are single instructions and never
// tear at the hardware level; there is deliberately NO C++ atomic wrapper (the struct
// is a cross-DLL mapped-section ABI — layout is frozen). A stale read of a monotonic
// counter is harmless.
#pragma warning(push)
#pragma warning(disable : 4324)  // 'structure padded due to alignment specifier' — intentional (cache line)
struct alignas(64) GuardSlot {
    char          name[kNameLen];   // guard plugin name, NUL-padded ("" = unclaimed)
    std::uint64_t fireCount;        // cave LOCK-INC on fire; 0 = armed-but-never-fired
    std::uint64_t armed;            // 1 once the guard claimed this slot (install proof)
    std::uint64_t reserved[2];
};
static_assert(sizeof(GuardSlot) == 64, "GuardSlot must be one cache line");

struct SharedBlock {
    std::uint32_t magic;            // set LAST by the creator; readers gate on it
    std::uint32_t version;
    std::uint32_t slotCount;        // kMaxSlots
    volatile LONG claimCursor;      // InterlockedIncrement-claimed (next free slot index)
    GuardSlot     slots[kMaxSlots]; // 64-byte aligned → header is padded to a cache line
};
// Cross-DLL ABI: Miin and EVERY guard plugin compile this header independently and map
// the same section — the layout must agree byte-for-byte or counters silently corrupt.
static_assert(offsetof(GuardSlot, fireCount) == 32,
              "fireCount offset changed — re-verify the guard caves' lock-inc target VA");
static_assert(sizeof(SharedBlock) == 64 + kMaxSlots * sizeof(GuardSlot),
              "SharedBlock layout drift — Miin/guard ABI mismatch");
#pragma warning(pop)

// ── WRITER side (guard plugins) ───────────────────────────────────────────────
// Map-or-create the section and CLAIM a slot for `guardName`, returning the slot (use
// &slot->fireCount as the cave's `lock inc` VA). Does NOT mark the slot armed — call
// `markArmed(slot)` AFTER the guard's branch is actually written, so Miin's armed count
// reflects guards that truly installed, not just claimed (Codex MED). Call ONCE at guard
// install (post-kPostLoad, single-threaded SKSE phase — no claim race). NEVER CloseHandle
// the mapping (keep it alive for process lifetime). Returns a valid, writable slot always.
// `out_fellBack` optional — nullptr-safe): set to true whenever the RETURNED
// slot is the process-local fallback rather than a real shared-section slot (map failure,
// stale/foreign layout, OR the 16-slot cap reached). The header stays dependency-free (no
// logger include), so it can't warn itself — a caller that wants the 17th-guard case
// observable passes a bool* and logs through its OWN logger when it comes back true.
inline GuardSlot* claimSlot(const char* guardName, bool* out_fellBack = nullptr) noexcept {
    static GuardSlot s_fallback{};         // always-valid slot if the section can't map
    if (out_fellBack) *out_fellBack = false;
    auto fallback = [&]() -> GuardSlot* { if (out_fellBack) *out_fellBack = true; return &s_fallback; };

    HANDLE h = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                    0, sizeof(SharedBlock), kSectionName);
    if (!h) return fallback();
    const bool firstCreate = (::GetLastError() != ERROR_ALREADY_EXISTS);
    auto* blk = static_cast<SharedBlock*>(
        ::MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedBlock)));
    if (!blk) return fallback();           // mapping kept implicitly via the section name
    if (firstCreate) {                     // creator inits; magic published LAST (Codex MED — barrier)
        blk->version = kVersion;
        blk->slotCount = kMaxSlots;
        blk->claimCursor = 0;
        ::MemoryBarrier();                 // ensure version/slotCount/cursor are visible before magic
        blk->magic = kMagic;               // readers gate on magic → they never see a half-init block
    } else {
        // Existing section: gate on magic/version BEFORE claiming into it.
        // Today every claimant runs serially on the SKSE main thread, so the bounded spin is
        // belt-and-suspenders for a theoretical concurrent creator mid-init; the version check
        // rejects a stale/foreign layout instead of corrupting it.
        for (int i = 0; i < 4096 && blk->magic != kMagic; ++i) { ::YieldProcessor(); }
        if (blk->magic != kMagic || blk->version != kVersion) {
            ::UnmapViewOfFile(blk);        // reject path: don't leak the view (Codex LOW)
            return fallback();
        }
    }
    const LONG idx = ::InterlockedIncrement(&blk->claimCursor) - 1;   // 0-based
    if (idx < 0 || static_cast<std::uint32_t>(idx) >= kMaxSlots) {
        ::UnmapViewOfFile(blk);            // reject path leaked the view -- fixed,
                                            // same pattern as the magic/version reject above.
        return fallback();
    }
    GuardSlot& s = blk->slots[idx];
    std::memset(s.name, 0, kNameLen);
    std::strncpy(s.name, guardName ? guardName : "?", kNameLen - 1);  // null-name hardening (Codex LOW)
    s.fireCount = 0;
    s.armed = 0;                           // set by markArmed() once the branch is live
    return &s;
}

// Mark a claimed slot armed — call ONLY after the guard's branch was written (install
// confirmed). Until then the slot reads armed=0 and Miin's reader skips it.
// MemoryBarrier before the publish, same idiom as the magic-word publish above:
// `armed` is a READER-TRUSTED gate (Miin only reads the rest of the slot once armed==1), so its
// write must not be reorderable ahead of the fireCount/name initialization in claimSlot.
inline void markArmed(GuardSlot* a_slot) noexcept {
    if (!a_slot) return;
    ::MemoryBarrier();
    a_slot->armed = 1;
}

// ── READER side (Miin Module 3) ───────────────────────────────────────────────
// Map-or-CREATE the section so the reader's view EXISTS BEFORE any guard writes — the
// guards arm on a DEFERRED task, AFTER Miin's onPostLoad/onDataLoaded, so a plain
// openForRead() at load time races and can read nothing. The
// reader creates+inits the header if it wins the create; the guards' claimSlot then
// find-or-claims into the same section. The returned read view is process-lifetime
// (mapping leaked deliberately) so onCrash reads it allocation-free. Mapped read-WRITE
// (to init the header) but Miin only ever READS it. nullptr only on a hard API failure.
inline const SharedBlock* ensureSection() noexcept {
    HANDLE h = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                    0, sizeof(SharedBlock), kSectionName);
    if (!h) return nullptr;
    const bool firstCreate = (::GetLastError() != ERROR_ALREADY_EXISTS);
    auto* blk = static_cast<SharedBlock*>(
        ::MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedBlock)));
    if (!blk) return nullptr;
    if (firstCreate) {                     // creator inits; magic published LAST (barrier)
        blk->version = kVersion;
        blk->slotCount = kMaxSlots;
        blk->claimCursor = 0;
        ::MemoryBarrier();
        blk->magic = kMagic;
    } else {
        // Existing section: validate magic/version instead of reading blind
        // openForRead always did this; ensureSection didn't). Bounded spin covers a
        // theoretical concurrent creator mid-init.
        for (int i = 0; i < 4096 && blk->magic != kMagic; ++i) { ::YieldProcessor(); }
        if (blk->magic != kMagic || blk->version != kVersion) {
            ::UnmapViewOfFile(blk);
            return nullptr;
        }
    }
    return blk;
}

// Open the section READ-ONLY (does NOT create it). Returns nullptr until something has
// created it. Retained for an external read-only consumer; Miin Module 3 uses
// ensureSection() instead (it must not lose the create race with the guards).
inline const SharedBlock* openForRead() noexcept {
    HANDLE h = ::OpenFileMappingW(FILE_MAP_READ, FALSE, kSectionName);
    if (!h) return nullptr;
    auto* blk = static_cast<const SharedBlock*>(
        ::MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(SharedBlock)));
    ::CloseHandle(h);                      // the view survives the handle close
    if (blk && blk->magic == kMagic && blk->version == kVersion) return blk;
    if (blk) ::UnmapViewOfFile(blk);       // reject path: don't leak the view (Codex LOW)
    return nullptr;
}

} // namespace miin::telemetry
