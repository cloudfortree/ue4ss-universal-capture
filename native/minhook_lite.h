#pragma once

#include <windows.h>
#include <stdint.h>
#include <atomic>
#include <cstddef>

namespace uecap::hook {

enum class DetourFailureReason : uint8_t {
    None                 = 0,
    Transient            = 1,
    PermanentUnsupported = 2
};

struct TestRelocStats {
    size_t stagedCount        = 0;
    size_t appliedBeforeFail  = 0;
    size_t rolledBackCount    = 0;
    bool   targetPublished    = false;
    bool   targetRestored     = false;
    bool   trampolineRetained = false;
};

struct DetourSlot {
    void*               target             = nullptr; // Resolved real function entry
    void*               detour             = nullptr; // Our hook function
    void*               trampoline         = nullptr; // Callable original prologue + jump back
    uint32_t            trampSize          = 0;       // Valid executable bytes in trampoline
    uint8_t             origBytes[16]{};
    uint8_t             patchedBytes[16]{};
    void*               patchBase          = nullptr; // Atomic CAS base address
    size_t              patchProtLen       = 0;       // Atomic CAS VirtualProtect span
    uint8_t             patchMode          = 0;       // 0=aligned8, 1=aligned16(CMPXCHG16B)
    LONGLONG            origEntryLo        = 0;
    LONGLONG            origEntryHi        = 0;
    LONGLONG            patchedEntryLo     = 0;
    LONGLONG            patchedEntryHi     = 0;
    uint8_t             origOffsets[16]{};            // Instruction map for thread RIP relocation
    uint8_t             trampOffsets[16]{};
    uint8_t             instCount          = 0;
    uint32_t            patchLen           = 0;
    DetourFailureReason lastFailReason     = DetourFailureReason::None;
    std::atomic<bool>   installed{ false };
    std::atomic<bool>   chainedCannotFree{ false };   // Set if a later overlay patched over our entry
    std::atomic<bool>   slotRetired{ false };         // Set if published trampoline/thunk was rolled back (retained for post-snapshot callers)
    std::atomic<bool>   quarantined{ false };         // Set if published entry/RIP rollback failed (target + slot permanently quarantined)

    void Reset() {
        target         = nullptr;
        detour         = nullptr;
        trampoline     = nullptr;
        trampSize      = 0;
        patchBase      = nullptr;
        patchProtLen   = 0;
        patchMode      = 0;
        origEntryLo    = 0;
        origEntryHi    = 0;
        patchedEntryLo = 0;
        patchedEntryHi = 0;
        instCount      = 0;
        patchLen       = 0;
        lastFailReason = DetourFailureReason::None;
        for (auto& b : origBytes)    b = 0;
        for (auto& b : patchedBytes) b = 0;
        for (auto& b : origOffsets)  b = 0;
        for (auto& b : trampOffsets) b = 0;
        installed.store(false, std::memory_order_release);
        chainedCannotFree.store(false, std::memory_order_release);
        slotRetired.store(false, std::memory_order_release);
        quarantined.store(false, std::memory_order_release);
    }
};

// Pins `main.dll` in process address space for process lifetime (`GET_MODULE_HANDLE_EX_FLAG_PIN`)
// BEFORE installing graphics/audio detours so neither unload nor overlay chains can unmap active stubs.
bool PinModuleForProcessLifetime(const void* addressInModule);

// Resolves trivial x64 import thunks (`FF 25 disp32`) up to 3 hops to the real target entry address.
void* ResolveDetourTarget(void* rawTarget);

// Optional lock-free publication gate evaluated right before publishing `*outOrigFn` and executing
// the hardware-atomic CAS on target code (MUST be strictly lock-free because sibling threads are frozen!).
struct DetourPublishGate {
    bool (*tryEnter)(void* ctx) = nullptr;
    void (*leave)(void* ctx)    = nullptr;
    void* ctx                   = nullptr;
};

// Transaction-safe x64 inline detour:
//   1. Freezes sibling threads FIRST, then takes a single immutable 32-byte prologue snapshot;
//   2. Decodes, builds trampoline, and verifies frozen thread RIPs strictly from that immutable snapshot;
//   3. Evaluates optional lock-free `publishGate->tryEnter` before publishing `*outOrigFn` & atomic CAS;
//   4. Performs single-instruction aligned atomic CAS covering the FULL relocated `[target, target+copied)` window;
//   5. On SetThreadContext failure, attempts ownership-checked CAS restore of target before rolling back RIPs;
//   6. Never VirtualFrees live trampolines once published to external callers.
bool InstallDetour(
    void*                    rawTarget,
    void*                    detourFn,
    DetourSlot&              outSlot,
    std::atomic<void*>*      outOrigFn,
    char*                    errBuf      = nullptr,
    size_t                   errCap      = 0,
    const DetourPublishGate* publishGate = nullptr);

// Overload for legacy raw-pointer storage (publishes via atomic_ref<void*>::store(..., seq_cst)).
bool InstallDetour(
    void*                    rawTarget,
    void*                    detourFn,
    DetourSlot&              outSlot,
    void**                   outOrigFn,
    char*                    errBuf      = nullptr,
    size_t                   errCap      = 0,
    const DetourPublishGate* publishGate = nullptr);

// Safely unhooks if our patch still owns entry (verified AFTER freezing sibling threads via atomic CAS).
// If a third-party overlay chained over our entry after install, preserves the chain and keeps
// the trampoline page resident (setting slot.chainedCannotFree = true).
bool RemoveDetour(DetourSlot& slot);

// Test fault-injection hooks (no-op in production; used by verify_game_thread_cpp Case 12F).
using TestAfterSnapshotCallback = void(*)(void* target, void* userCtx);
using TestBeforeCasCallback     = void(*)(void* target, void* userCtx);
using TestAfterCasCallback      = void(*)(void* target, void* userCtx);
void SetTestFaultInjection(TestBeforeCasCallback beforeCasCb, void* beforeCasCtx, bool failSetThreadContextOnce);
void SetTestFaultInjectionEx(
    TestBeforeCasCallback beforeCasCb,
    void*                 beforeCasCtx,
    TestAfterCasCallback  afterCasCb,
    void*                 afterCasCtx,
    int                   failSetThreadContextAtIndex);
void SetTestAfterSnapshotInjection(TestAfterSnapshotCallback afterSnapCb, void* afterSnapCtx);
TestRelocStats GetLastTestRelocStats();

// Append-only, fixed-capacity multi-vtable / multi-proxy detour slot table.
// Each distinct resolved target address receives a permanent monotonic slot index [0..kCapacity-1],
// its own static detour thunk, and its own immutable `std::atomic<void*>` trampoline pointer.
// Slots are NEVER uninstalled or reused so an in-flight relay can NEVER observe a rebound target.
template <typename FnSig, size_t kCapacity = 8>
struct MultiDetourGroup {
    static constexpr size_t kMaxSlots = kCapacity;

    SRWLOCK               lock = SRWLOCK_INIT;
    DetourSlot            slots[kCapacity]{};
    void*                 targets[kCapacity]{};
    std::atomic<void*>    origFns[kCapacity]{};
    std::atomic<uint32_t> count{ 0 };

    // Returns true if `rawTarget` is already hooked in this group or was newly installed.
    // `thunks` must supply `kCapacity` distinct static detour functions where `thunks[idx]` invokes `GetOrig(idx)`.
    bool InstallUnique(
        void*                    rawTarget,
        void* const (&thunks)[kCapacity],
        bool*                    outNewlyInstalled = nullptr,
        char*                    errBuf            = nullptr,
        size_t                   errCap            = 0,
        DetourFailureReason*     outFailReason     = nullptr,
        const DetourPublishGate* publishGate       = nullptr)
    {
        if (outNewlyInstalled) *outNewlyInstalled = false;
        if (outFailReason) *outFailReason = DetourFailureReason::None;
        void* resolved = ResolveDetourTarget(rawTarget);
        if (!resolved) {
            if (outFailReason) *outFailReason = DetourFailureReason::PermanentUnsupported;
            return false;
        }

        AcquireSRWLockExclusive(&lock);
        const uint32_t cur = count.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < cur; ++i) {
            if (targets[i] != nullptr && targets[i] == resolved) {
                const bool isInst = slots[i].installed.load(std::memory_order_acquire);
                const bool isQuar = slots[i].quarantined.load(std::memory_order_acquire);
                if (isInst) {
                    ReleaseSRWLockExclusive(&lock);
                    return true;
                }
                if (isQuar) {
                    if (outFailReason) *outFailReason = DetourFailureReason::PermanentUnsupported;
                    ReleaseSRWLockExclusive(&lock);
                    return false;
                }
            }
        }
        if (cur >= kCapacity) {
            if (outFailReason) *outFailReason = DetourFailureReason::PermanentUnsupported;
            ReleaseSRWLockExclusive(&lock);
            if (errBuf && errCap) {
                errBuf[0] = '\0';
            }
            return false;
        }
        const uint32_t slotIdx = cur;
        const bool ok = InstallDetour(
            resolved, thunks[slotIdx], slots[slotIdx], &origFns[slotIdx], errBuf, errCap, publishGate);
        if (ok) {
            targets[slotIdx] = resolved;
            count.store(cur + 1, std::memory_order_release);
            if (outNewlyInstalled) *outNewlyInstalled = true;
        } else if (slots[slotIdx].quarantined.load(std::memory_order_acquire)) {
            // Trampoline & thunk were already published and rollback could not safely reclaim entry/RIPs:
            // permanently consume and quarantine `slotIdx` & `resolved` so neither is ever reused!
            targets[slotIdx] = resolved;
            count.store(cur + 1, std::memory_order_release);
            if (outFailReason) *outFailReason = DetourFailureReason::PermanentUnsupported;
        } else if (slots[slotIdx].slotRetired.load(std::memory_order_acquire)) {
            // Entry was atomically restored, but trampoline & thunk were briefly published to post-snapshot threads:
            // permanently retire `slotIdx` (keeping `origFns[slotIdx]` & trampoline alive) while leaving `resolved`
            // eligible to retry cleanly in `slotIdx + 1` (if capacity remains)!
            targets[slotIdx] = nullptr;
            count.store(cur + 1, std::memory_order_release);
            if (outFailReason) {
                *outFailReason = ((cur + 1) < kCapacity)
                    ? DetourFailureReason::Transient
                    : DetourFailureReason::PermanentUnsupported;
            }
        } else {
            if (outFailReason) *outFailReason = slots[slotIdx].lastFailReason;
        }
        ReleaseSRWLockExclusive(&lock);
        return ok;
    }

    FnSig GetOrig(size_t idx) const {
        return reinterpret_cast<FnSig>(origFns[idx].load(std::memory_order_acquire));
    }

    FnSig FindOrigForTarget(void* rawTarget) const {
        void* resolved = ResolveDetourTarget(rawTarget);
        if (!resolved) return nullptr;
        const uint32_t cur = count.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < cur && i < kCapacity; ++i) {
            if (targets[i] == resolved && slots[i].installed.load(std::memory_order_acquire)) {
                return reinterpret_cast<FnSig>(origFns[i].load(std::memory_order_acquire));
            }
        }
        return nullptr;
    }

    bool HasAnyInstalled() const {
        const uint32_t cur = count.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < cur && i < kCapacity; ++i) {
            if (slots[i].installed.load(std::memory_order_acquire)) return true;
        }
        return false;
    }
};

// Explicitly load a system DLL from %SystemRoot%\System32 (bypassing game-folder proxy DLLs like
// dxgi.dll / ReShade / Streamline interposers when discovering true OS COM vtables).
HMODULE LoadSystem32Module(const wchar_t* dllName);

// Checks whether a system DLL is already loaded in the current process without forcing it to load.
HMODULE GetLoadedSystem32OrProcessModule(const wchar_t* dllName);

} // namespace uecap::hook
