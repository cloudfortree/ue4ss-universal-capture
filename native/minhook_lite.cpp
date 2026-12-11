#include "minhook_lite.h"

#include <intrin.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>

namespace uecap::hook {

namespace {

SRWLOCK g_hookMutex = SRWLOCK_INIT;
std::vector<void*> g_installedTargets;

struct DecodedInst {
    uint8_t len          = 0;
    bool    isRipRel     = false;
    uint8_t dispOffset   = 0;
    uint8_t dispSize     = 0; // 1 or 4
    bool    isRelBranch  = false;
    bool    isCondBranch = false;
    uint8_t condCode     = 0; // 0..15 for Jcc
    bool    isCall       = false;
    bool    isIndJmpRip  = false; // FF 25 disp32
    bool    isTerminator = false; // RET / RETF / INT3
    bool    unsupported  = false;
};

DecodedInst DecodeX64(const uint8_t* p) {
    DecodedInst d{};
    size_t i = 0;

    bool has66 = false;
    bool has67 = false;
    uint8_t rex = 0;
    while (i < 15) {
        uint8_t b = p[i];
        if (b == 0x66) { has66 = true; ++i; continue; }
        if (b == 0x67) { has67 = true; ++i; continue; }
        if (b == 0xF0 || b == 0xF2 || b == 0xF3 ||
            b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26 || b == 0x64 || b == 0x65) {
            ++i; continue;
        }
        if (b >= 0x40 && b <= 0x4F) { rex = b; ++i; continue; }
        break;
    }
    if (has67) {
        d.unsupported = true;
        return d;
    }

    uint8_t op = p[i++];

    if (op == 0xC3 || op == 0xCB || op == 0xCC) {
        d.len = static_cast<uint8_t>(i);
        d.isTerminator = true;
        return d;
    }
    if ((op >= 0x50 && op <= 0x5F) || op == 0x90 || op == 0x9C || op == 0x9D) {
        d.len = static_cast<uint8_t>(i);
        return d;
    }
    if (op >= 0xB0 && op <= 0xB7) {
        d.len = static_cast<uint8_t>(i + 1);
        return d;
    }
    if (op >= 0xB8 && op <= 0xBF) {
        size_t imm = (rex & 0x08) ? 8 : (has66 ? 2 : 4);
        d.len = static_cast<uint8_t>(i + imm);
        return d;
    }
    if (op == 0xC2) {
        d.len = static_cast<uint8_t>(i + 2);
        d.isTerminator = true;
        return d;
    }
    if (op == 0xEB) {
        d.isRelBranch = true;
        d.dispOffset = static_cast<uint8_t>(i);
        d.dispSize = 1;
        d.len = static_cast<uint8_t>(i + 1);
        return d;
    }
    if (op >= 0x70 && op <= 0x7F) {
        d.isRelBranch = true;
        d.isCondBranch = true;
        d.condCode = op & 0x0F;
        d.dispOffset = static_cast<uint8_t>(i);
        d.dispSize = 1;
        d.len = static_cast<uint8_t>(i + 1);
        return d;
    }
    if (op == 0xE9 || op == 0xE8) {
        d.isRelBranch = true;
        d.isCall = (op == 0xE8);
        d.dispOffset = static_cast<uint8_t>(i);
        d.dispSize = 4;
        d.len = static_cast<uint8_t>(i + 4);
        return d;
    }
    if (op == 0x6A) { d.len = static_cast<uint8_t>(i + 1); return d; }
    if (op == 0x68) { d.len = static_cast<uint8_t>(i + 4); return d; }

    if (op == 0x04 || op == 0x0C || op == 0x14 || op == 0x1C || op == 0x24 || op == 0x2C || op == 0x34 || op == 0x3C || op == 0xA8) {
        d.len = static_cast<uint8_t>(i + 1);
        return d;
    }
    if (op == 0x05 || op == 0x0D || op == 0x15 || op == 0x1D || op == 0x25 || op == 0x2D || op == 0x35 || op == 0x3D || op == 0xA9) {
        d.len = static_cast<uint8_t>(i + (has66 ? 2 : 4));
        return d;
    }

    bool twoByte = false;
    if (op == 0x0F) {
        twoByte = true;
        op = p[i++];
        if (op >= 0x80 && op <= 0x8F) {
            d.isRelBranch = true;
            d.isCondBranch = true;
            d.condCode = op & 0x0F;
            d.dispOffset = static_cast<uint8_t>(i);
            d.dispSize = 4;
            d.len = static_cast<uint8_t>(i + 4);
            return d;
        }
        // ENDBR64: F3 0F 1E FA
        if (op == 0x1E && p[i] == 0xFA) {
            d.len = static_cast<uint8_t>(i + 1);
            return d;
        }
        if (op == 0x38 || op == 0x3A) {
            d.unsupported = true;
            return d;
        }
    }

    bool hasModRM = false;
    size_t immBytes = 0;

    if (!twoByte) {
        if ((op & 0xC4) == 0x00 ||
            op == 0x63 ||
            (op >= 0x84 && op <= 0x8F) ||
            op == 0xFE || op == 0xFF) {
            hasModRM = true;
        } else if (op == 0x80 || op == 0x82 || op == 0x83 || op == 0xC0 || op == 0xC1 || op == 0xC6) {
            hasModRM = true;
            immBytes = 1;
        } else if (op == 0x81 || op == 0xC7 || op == 0x69) {
            hasModRM = true;
            immBytes = has66 ? 2 : 4;
        } else if (op == 0x6B) {
            hasModRM = true;
            immBytes = 1;
        } else if (op == 0xF6) {
            hasModRM = true;
            uint8_t reg = (p[i] >> 3) & 7;
            if (reg == 0 || reg == 1) immBytes = 1;
        } else if (op == 0xF7) {
            hasModRM = true;
            uint8_t reg = (p[i] >> 3) & 7;
            if (reg == 0 || reg == 1) immBytes = has66 ? 2 : 4;
        } else if (op >= 0xD0 && op <= 0xD3) {
            hasModRM = true;
        }
    } else {
        if (op == 0x1F || op == 0x10 || op == 0x11 || op == 0x28 || op == 0x29 ||
            (op >= 0x40 && op <= 0x4F) || op == 0x57 || (op >= 0x90 && op <= 0x9F) ||
            op == 0xAF || op == 0xB6 || op == 0xB7 || op == 0xBE || op == 0xBF ||
            op == 0xBC || op == 0xBD) {
            hasModRM = true;
        }
    }

    if (!hasModRM) {
        d.unsupported = true;
        return d;
    }

    uint8_t modrm = p[i++];
    uint8_t mod = (modrm >> 6) & 3;
    uint8_t reg = (modrm >> 3) & 7;
    uint8_t rm  = modrm & 7;

    if (!twoByte && op == 0xFF) {
        if (mod == 0 && rm == 5 && reg == 4) {
            d.isIndJmpRip = true;
        } else if (reg == 4 || reg == 5) {
            // Register/indirect JMP not RIP-relative cannot safely continue fallthrough
            d.isTerminator = true;
        } else if (reg == 1 || reg == 7) {
            d.unsupported = true;
            return d;
        }
    }

    if (mod != 3) {
        if (rm == 4) {
            uint8_t sib = p[i++];
            uint8_t base = sib & 7;
            if (mod == 0 && base == 5) {
                i += 4;
            }
        }
        if (mod == 0 && rm == 5) {
            d.isRipRel = true;
            d.dispOffset = static_cast<uint8_t>(i);
            d.dispSize = 4;
            i += 4;
        } else if (mod == 1) {
            i += 1;
        } else if (mod == 2) {
            i += 4;
        }
    }

    i += immBytes;
    d.len = static_cast<uint8_t>(i);
    return d;
}

void* AllocNearbyExecutablePage(void* origin) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    const uintptr_t base = reinterpret_cast<uintptr_t>(origin);
    const uintptr_t maxDelta = 0x70000000ULL; // +-1.75 GB safe rel32 window

    for (uintptr_t delta = gran; delta < maxDelta; delta += gran) {
        if (base > delta + gran) {
            uintptr_t cand = (base - delta) & ~(gran - 1);
            if (void* mem = VirtualAlloc(reinterpret_cast<void*>(cand), 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) {
                return mem;
            }
        }
        uintptr_t candUp = (base + delta) & ~(gran - 1);
        if (void* mem = VirtualAlloc(reinterpret_cast<void*>(candUp), 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) {
            return mem;
        }
    }
    return nullptr;
}

void WriteAbsJmp(uint8_t*& dst, uintptr_t targetAddr) {
    dst[0] = 0xFF;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    std::memcpy(dst + 6, &targetAddr, sizeof(targetAddr));
    dst += 14;
}

void WriteAbsCall(uint8_t*& dst, uintptr_t targetAddr) {
    dst[0] = 0xFF;
    dst[1] = 0x15;
    dst[2] = 0x02;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    dst[6] = 0xEB;
    dst[7] = 0x08;
    std::memcpy(dst + 8, &targetAddr, sizeof(targetAddr));
    dst += 16;
}

// Optional test fault-injection state (no-op unless explicitly armed by unit tests).
std::atomic<TestAfterSnapshotCallback> g_testAfterSnapCb{ nullptr };
std::atomic<void*>                     g_testAfterSnapCtx{ nullptr };
std::atomic<TestBeforeCasCallback>     g_testBeforeCasCb{ nullptr };
std::atomic<void*>                     g_testBeforeCasCtx{ nullptr };
std::atomic<TestAfterCasCallback>      g_testAfterCasCb{ nullptr };
std::atomic<void*>                     g_testAfterCasCtx{ nullptr };
std::atomic<int>                       g_testFailSetThreadCtxAtIdx{ -1 };
TestRelocStats                         g_lastTestRelocStats{};

bool CpuSupportsCmpxchg16b() {
    static const bool s_has = []() {
        int regs[4]{};
        __cpuid(regs, 1);
        return (regs[2] & (1 << 13)) != 0;
    }();
    return s_has;
}

struct AtomicPatchDesc {
    void*    base    = nullptr;
    size_t   protLen = 8;
    uint8_t  mode    = 0; // 0=aligned 8B CAS, 1=aligned 16B CMPXCHG16B
    LONGLONG origLo  = 0;
    LONGLONG origHi  = 0;
    LONGLONG patchLo = 0;
    LONGLONG patchHi = 0;
};

// Constructs hardware-aligned single-instruction CAS descriptor strictly from the immutable snapshot pair
// `(prefix16[0..off16), snap[0..32))` captured while sibling threads were frozen — ZERO re-read of live memory!
// Rejects cross-16B unaligned entrypoints (`(addr & 15) > 11`) fail-closed to honor Microsoft's 8B/16B alignment
// contract and guarantee zero cross-cache-line split-lock (`#AC`) faults.
bool BuildAtomicPatch5FromSnapshot(
    uint8_t*         target,
    const uint8_t    prefix16[16],
    size_t           off16,
    const uint8_t    snap[32],
    const uint8_t    patch5[5],
    size_t           copied,
    AtomicPatchDesc& outDesc)
{
    outDesc = AtomicPatchDesc{};
    const uintptr_t addr = reinterpret_cast<uintptr_t>(target);
    const size_t    off8 = static_cast<size_t>(addr & 7u);
    if (off16 > 11u) {
        return false; // Cross-16B (and potentially cross-64B cache line): no aligned 8B/16B atomic CAS exists.
    }

    const size_t cover = std::max<size_t>(5u, copied);
    // Single-instruction hardware-atomic CAS MUST cover the ENTIRE relocated instruction window
    // `[target, target + cover)` — never fall back to a narrower 8B CAS that leaves relocated tail bytes
    // unverified against concurrent post-snapshot mutation!
    if (off8 + cover <= 8u) {
        const uintptr_t base8 = addr & ~uintptr_t(7u);
        const uintptr_t base16 = addr & ~uintptr_t(15u);
        const size_t    deltaInPrefix = static_cast<size_t>(base8 - base16);
        uint8_t buf[8]{};
        if (off8 > 0) {
            std::memcpy(buf, prefix16 + deltaInPrefix, off8);
        }
        std::memcpy(buf + off8, snap, 8u - off8);
        std::memcpy(&outDesc.origLo, buf, 8);
        std::memcpy(buf + off8, patch5, 5);
        std::memcpy(&outDesc.patchLo, buf, 8);
        outDesc.base    = reinterpret_cast<void*>(base8);
        outDesc.protLen = 8;
        outDesc.mode    = 0;
        return true;
    }

    if (off16 + cover > 16u || !CpuSupportsCmpxchg16b()) {
        return false; // Relocated instruction window crosses 16B boundary or CPU lacks CMPXCHG16B: fail closed.
    }
    const uintptr_t base16 = addr & ~uintptr_t(15u);
    uint8_t buf[16]{};
    if (off16 > 0) {
        std::memcpy(buf, prefix16, off16);
    }
    std::memcpy(buf + off16, snap, 16u - off16);
    std::memcpy(&outDesc.origLo, buf, 8);
    std::memcpy(&outDesc.origHi, buf + 8, 8);
    std::memcpy(buf + off16, patch5, 5);
    std::memcpy(&outDesc.patchLo, buf, 8);
    std::memcpy(&outDesc.patchHi, buf + 8, 8);
    outDesc.base    = reinterpret_cast<void*>(base16);
    outDesc.protLen = 16;
    outDesc.mode    = 1;
    return true;
}

bool AtomicCompareExchangePatch(const AtomicPatchDesc& d, bool applyForward) {
    const LONGLONG expLo = applyForward ? d.origLo : d.patchLo;
    const LONGLONG expHi = applyForward ? d.origHi : d.patchHi;
    const LONGLONG desLo = applyForward ? d.patchLo : d.origLo;
    const LONGLONG desHi = applyForward ? d.patchHi : d.origHi;
    if (d.mode == 1) {
        LONGLONG cmp[2] = { expLo, expHi };
        return _InterlockedCompareExchange128(
            reinterpret_cast<volatile LONGLONG*>(d.base), desHi, desLo, cmp) == 1;
    }
    return InterlockedCompareExchange64(
        reinterpret_cast<volatile LONGLONG*>(d.base), desLo, expLo) == expLo;
}

class ScopedThreadTransaction {
public:
    ~ScopedThreadTransaction() { ResumeAll(); }

    // Enumerates sibling threads and pre-reserves storage BEFORE suspending any thread (zero heap lock while frozen!).
    bool FreezeAllOtherThreads() {
        ResumeAll();
        const DWORD myPid = GetCurrentProcessId();
        const DWORD myTid = GetCurrentThreadId();

        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) {
            return false;
        }

        bool threadOpFailed = false;
        THREADENTRY32 te{ sizeof(THREADENTRY32) };
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID == myPid && te.th32ThreadID != myTid) {
                    HANDLE ht = OpenThread(
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION | SYNCHRONIZE,
                        FALSE, te.th32ThreadID);
                    if (!ht) {
                        threadOpFailed = true;
                        break;
                    }
                    if (WaitForSingleObject(ht, 0) == WAIT_OBJECT_0) {
                        CloseHandle(ht);
                        continue;
                    }
                    m_threads.push_back(ht);
                }
            } while (Thread32Next(snap, &te));
            if (!threadOpFailed && GetLastError() != ERROR_NO_MORE_FILES) threadOpFailed = true;
        } else {
            threadOpFailed = true;
        }
        CloseHandle(snap);

        if (threadOpFailed) {
            ResumeAll();
            return false;
        }

        // Pre-reserve all staging slots BEFORE any SuspendThread so zero heap allocation occurs while frozen.
        m_staged.reserve(m_threads.size());
        for (HANDLE ht : m_threads) {
            if (SuspendThread(ht) == static_cast<DWORD>(-1)) {
                ResumeAll();
                return false;
            }
            ++m_suspended;
        }
        return true;
    }

    // Inspects already-frozen threads against [oldBase, oldBase + spanLen) without allocating or mutating CONTEXT.
    bool StageFromFrozen(
        uintptr_t      oldBase,
        size_t         spanLen,
        uintptr_t      newBase,
        const uint8_t* srcMap,
        const uint8_t* dstMap,
        uint8_t        mapCount)
    {
        m_staged.clear();
        for (HANDLE ht : m_threads) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            if (!GetThreadContext(ht, &ctx)) {
                if (WaitForSingleObject(ht, 0) == WAIT_OBJECT_0) continue;
                m_staged.clear();
                return false;
            }

            if (ctx.Rip >= oldBase && ctx.Rip < oldBase + spanLen) {
                if (newBase == 0) {
                    m_staged.clear();
                    return false;
                }
                const uint8_t off = static_cast<uint8_t>(ctx.Rip - oldBase);
                bool mapped = false;
                for (uint8_t k = 0; k < mapCount; ++k) {
                    if (srcMap[k] == off) {
                        StagedReloc sr{};
                        sr.thread     = ht;
                        sr.origCtx    = ctx;
                        sr.newCtx     = ctx;
                        sr.newCtx.Rip = newBase + dstMap[k];
                        m_staged.push_back(sr);
                        mapped = true;
                        break;
                    }
                }
                if (!mapped) {
                    m_staged.clear();
                    return false;
                }
            }
        }
        return true;
    }

    bool CheckNoneInsideFrozen(uintptr_t rangeBase, size_t rangeLen) {
        if (!rangeBase || rangeLen == 0) return true;
        for (HANDLE ht : m_threads) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            if (!GetThreadContext(ht, &ctx)) {
                if (WaitForSingleObject(ht, 0) == WAIT_OBJECT_0) continue;
                return false;
            }
            if (ctx.Rip >= rangeBase && ctx.Rip < rangeBase + rangeLen) {
                return false;
            }
        }
        return true;
    }

    bool CommitRelocations(int failAtIndex, size_t& outApplied) {
        outApplied = 0;
        if (failAtIndex == 0 && m_staged.empty()) {
            return false;
        }
        for (; outApplied < m_staged.size(); ++outApplied) {
            if (failAtIndex >= 0 && static_cast<size_t>(failAtIndex) == outApplied) {
                return false;
            }
            if (!SetThreadContext(m_staged[outApplied].thread, &m_staged[outApplied].newCtx)) {
                return false;
            }
        }
        return true;
    }

    size_t StagedCount() const { return m_staged.size(); }
    bool RollbackFailed() const { return m_rollbackFailed; }

    size_t RollbackAppliedRelocations(size_t appliedCount) {
        size_t restored = 0;
        for (size_t r = 0; r < appliedCount && r < m_staged.size(); ++r) {
            if (!SetThreadContext(m_staged[r].thread, &m_staged[r].origCtx)) {
                m_rollbackFailed = true;
            } else {
                ++restored;
            }
        }
        return restored;
    }

    void ResumeAll() {
        for (size_t i = 0; i < m_suspended; ++i) ResumeThread(m_threads[i]);
        m_suspended = 0;
        for (HANDLE ht : m_threads) CloseHandle(ht);
        m_threads.clear();
        m_staged.clear();
    }

private:
    struct StagedReloc {
        HANDLE  thread  = nullptr;
        CONTEXT origCtx {};
        CONTEXT newCtx  {};
    };
    size_t m_suspended = 0;
    bool m_rollbackFailed = false;
    std::vector<HANDLE>      m_threads;
    std::vector<StagedReloc> m_staged;
};

// Decodes and emits trampoline strictly from an immutable `snap` copy (never re-reading live `target` bytes!).
bool BuildTrampolineFromSnapshot(
    const uint8_t* targetAddr,
    const uint8_t  snap[32],
    uint8_t*       trampMem,
    DetourSlot&    outSlot,
    size_t&        outCopied,
    char*          errBuf,
    size_t         errCap)
{
    constexpr size_t kNeededBytes = 5;
    uint8_t* trampWrite = trampMem;
    size_t copied = 0;
    bool terminatedBranch = false;
    uintptr_t externalBranchTargets[16]{};
    size_t externalBranchCount = 0;

    outSlot.Reset();

    while (copied < kNeededBytes) {
        const uint8_t* snapInstPtr   = snap + copied;
        const uint8_t* targetInstPtr = targetAddr + copied;
        DecodedInst inst = DecodeX64(snapInstPtr);
        if (inst.unsupported || inst.len == 0 ||
            copied + inst.len > sizeof(outSlot.origBytes) ||
            copied + inst.len > 32 ||
            outSlot.instCount >= 16)
        {
            if (errBuf && errCap) {
                std::snprintf(errBuf, errCap,
                    "Unsupported prologue byte sequence at +%zu: %02X %02X %02X %02X",
                    copied, snapInstPtr[0], snapInstPtr[1], snapInstPtr[2], snapInstPtr[3]);
            }
            return false;
        }

        outSlot.origOffsets[outSlot.instCount]  = static_cast<uint8_t>(copied);
        outSlot.trampOffsets[outSlot.instCount] = static_cast<uint8_t>(trampWrite - trampMem);
        ++outSlot.instCount;

        if (inst.isIndJmpRip) {
            int32_t disp = 0;
            std::memcpy(&disp, snapInstPtr + inst.dispOffset, 4);
            uintptr_t ptrLoc = reinterpret_cast<uintptr_t>(targetInstPtr + inst.len) + static_cast<intptr_t>(disp);
            uintptr_t dest = *reinterpret_cast<const uintptr_t*>(ptrLoc);
            WriteAbsJmp(trampWrite, dest);
            copied += inst.len;
            terminatedBranch = true;
            break;
        } else if (inst.isRelBranch) {
            int64_t rel = 0;
            if (inst.dispSize == 1) {
                rel = *reinterpret_cast<const int8_t*>(snapInstPtr + inst.dispOffset);
            } else {
                int32_t r32 = 0;
                std::memcpy(&r32, snapInstPtr + inst.dispOffset, 4);
                rel = r32;
            }
            uintptr_t branchTarget = reinterpret_cast<uintptr_t>(targetInstPtr + inst.len) + rel;
            if (branchTarget == reinterpret_cast<uintptr_t>(targetAddr)) {
                branchTarget = reinterpret_cast<uintptr_t>(trampMem);
            } else if (externalBranchCount < 16) {
                externalBranchTargets[externalBranchCount++] = branchTarget;
            }

            if (inst.isCondBranch) {
                trampWrite[0] = static_cast<uint8_t>(0x70 | inst.condCode);
                trampWrite[1] = 0x02;
                trampWrite[2] = 0xEB;
                trampWrite[3] = 0x0E;
                trampWrite += 4;
                WriteAbsJmp(trampWrite, branchTarget);
            } else if (inst.isCall) {
                WriteAbsCall(trampWrite, branchTarget);
            } else {
                WriteAbsJmp(trampWrite, branchTarget);
                copied += inst.len;
                terminatedBranch = true;
                break;
            }
        } else if (inst.isRipRel) {
            int32_t origDisp = 0;
            std::memcpy(&origDisp, snapInstPtr + inst.dispOffset, 4);
            uintptr_t refAddr = reinterpret_cast<uintptr_t>(targetInstPtr + inst.len) + static_cast<intptr_t>(origDisp);

            std::memcpy(trampWrite, snapInstPtr, inst.len);
            intptr_t newDisp = static_cast<intptr_t>(refAddr) - reinterpret_cast<intptr_t>(trampWrite + inst.len);
            if (newDisp < INT32_MIN || newDisp > INT32_MAX) {
                if (errBuf && errCap) std::snprintf(errBuf, errCap, "RIP-relative target out of +-2GB range");
                return false;
            }
            int32_t newDisp32 = static_cast<int32_t>(newDisp);
            std::memcpy(trampWrite + inst.dispOffset, &newDisp32, 4);
            trampWrite += inst.len;
        } else {
            std::memcpy(trampWrite, snapInstPtr, inst.len);
            trampWrite += inst.len;
            if (inst.isTerminator) {
                copied += inst.len;
                terminatedBranch = true;
                break;
            }
        }

        copied += inst.len;
    }

    if (copied < kNeededBytes) {
        for (size_t k = copied; k < kNeededBytes; ++k) {
            if (snap[k] != 0xCC && snap[k] != 0x90) {
                if (errBuf && errCap) std::snprintf(errBuf, errCap, "Short function/jump (%zu < 5 bytes) without padding", copied);
                return false;
            }
        }
        copied = kNeededBytes;
    }

    const uintptr_t tStart = reinterpret_cast<uintptr_t>(targetAddr);
    for (size_t i = 0; i < externalBranchCount; ++i) {
        if (externalBranchTargets[i] > tStart && externalBranchTargets[i] < tStart + copied) {
            if (errBuf && errCap) std::snprintf(errBuf, errCap, "Branch targets interior of patched prologue");
            return false;
        }
    }

    if (!terminatedBranch) {
        WriteAbsJmp(trampWrite, reinterpret_cast<uintptr_t>(targetAddr + copied));
    }
    outSlot.trampSize = static_cast<uint32_t>(trampWrite - trampMem);
    outCopied = copied;
    return true;
}

} // namespace

void SetTestFaultInjectionEx(
    TestBeforeCasCallback beforeCasCb,
    void*                 beforeCasCtx,
    TestAfterCasCallback  afterCasCb,
    void*                 afterCasCtx,
    int                   failSetThreadContextAtIndex)
{
    g_testBeforeCasCtx.store(beforeCasCtx, std::memory_order_release);
    g_testBeforeCasCb.store(beforeCasCb, std::memory_order_release);
    g_testAfterCasCtx.store(afterCasCtx, std::memory_order_release);
    g_testAfterCasCb.store(afterCasCb, std::memory_order_release);
    g_testFailSetThreadCtxAtIdx.store(failSetThreadContextAtIndex, std::memory_order_release);
}

void SetTestFaultInjection(TestBeforeCasCallback beforeCasCb, void* beforeCasCtx, bool failSetThreadContextOnce) {
    SetTestFaultInjectionEx(beforeCasCb, beforeCasCtx, nullptr, nullptr, failSetThreadContextOnce ? 0 : -1);
}

void SetTestAfterSnapshotInjection(TestAfterSnapshotCallback afterSnapCb, void* afterSnapCtx) {
    g_testAfterSnapCtx.store(afterSnapCtx, std::memory_order_release);
    g_testAfterSnapCb.store(afterSnapCb, std::memory_order_release);
}

TestRelocStats GetLastTestRelocStats() {
    AcquireSRWLockShared(&g_hookMutex);
    TestRelocStats copy = g_lastTestRelocStats;
    ReleaseSRWLockShared(&g_hookMutex);
    return copy;
}

bool PinModuleForProcessLifetime(const void* addressInModule) {
    HMODULE selfMod = nullptr;
    return GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(addressInModule),
        &selfMod) != FALSE;
}

HMODULE LoadSystem32Module(const wchar_t* dllName) {
    wchar_t sysDir[MAX_PATH]{};
    UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 32) {
        return LoadLibraryW(dllName);
    }
    wchar_t fullPath[MAX_PATH]{};
    std::swprintf(fullPath, MAX_PATH, L"%s\\%s", sysDir, dllName);
    if (HMODULE existing = GetModuleHandleW(fullPath)) {
        return existing;
    }
    return LoadLibraryExW(fullPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

HMODULE GetLoadedSystem32OrProcessModule(const wchar_t* dllName) {
    if (!dllName || !dllName[0]) return nullptr;
    wchar_t sysDir[MAX_PATH]{};
    UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 32) {
        wchar_t fullPath[MAX_PATH]{};
        std::swprintf(fullPath, MAX_PATH, L"%s\\%s", sysDir, dllName);
        if (HMODULE existing = GetModuleHandleW(fullPath)) {
            return existing;
        }
    }
    return GetModuleHandleW(dllName);
}

void* ResolveDetourTarget(void* rawTarget) {
    if (!rawTarget) return nullptr;
    uint8_t* target = static_cast<uint8_t*>(rawTarget);
    for (int hop = 0; hop < 3; ++hop) {
        if (target[0] == 0xFF && target[1] == 0x25) {
            int32_t disp = 0;
            std::memcpy(&disp, target + 2, 4);
            uintptr_t slotAddr = reinterpret_cast<uintptr_t>(target + 6) + static_cast<intptr_t>(disp);
            uintptr_t nextAddr = *reinterpret_cast<const uintptr_t*>(slotAddr);
            if (nextAddr != 0) {
                target = reinterpret_cast<uint8_t*>(nextAddr);
                continue;
            }
        }
        break;
    }
    return target;
}

bool InstallDetour(
    void*                    rawTarget,
    void*                    detourFn,
    DetourSlot&              outSlot,
    std::atomic<void*>*      outOrigFn,
    char*                    errBuf,
    size_t                   errCap,
    const DetourPublishGate* publishGate)
{
    if (!rawTarget || !detourFn || !outOrigFn) {
        outSlot.lastFailReason = DetourFailureReason::PermanentUnsupported;
        return false;
    }

    AcquireSRWLockExclusive(&g_hookMutex);
    g_lastTestRelocStats = TestRelocStats{};

    uint8_t* target = static_cast<uint8_t*>(ResolveDetourTarget(rawTarget));

    // Fail-closed BEFORE touching threads or allocating trampolines if entrypoint crosses a 16B boundary
    // (or needs CMPXCHG16B on a CPU lacking it): guarantees Microsoft-compliant aligned atomic CAS and zero split-locks.
    const uintptr_t targetAddr = reinterpret_cast<uintptr_t>(target);
    const size_t    off16      = static_cast<size_t>(targetAddr & 15u);
    const size_t    off8       = static_cast<size_t>(targetAddr & 7u);
    if (off16 > 11u || (off8 > 3u && !CpuSupportsCmpxchg16b())) {
        outSlot.lastFailReason = DetourFailureReason::PermanentUnsupported;
        ReleaseSRWLockExclusive(&g_hookMutex);
        if (errBuf && errCap) {
            std::snprintf(errBuf, errCap, "Target alignment (%zu mod 16) cannot be patched with aligned 8B/16B atomic CAS", off16);
        }
        return false;
    }

    for (void* existing : g_installedTargets) {
        if (existing == target) {
            outSlot.lastFailReason = DetourFailureReason::Transient;
            ReleaseSRWLockExclusive(&g_hookMutex);
            if (errBuf && errCap) std::snprintf(errBuf, errCap, "Target already hooked (%p)", target);
            return false;
        }
    }

    // Allocate executable trampoline page BEFORE freezing any sibling threads.
    uint8_t* trampMem = static_cast<uint8_t*>(AllocNearbyExecutablePage(target));
    if (!trampMem) {
        outSlot.lastFailReason = DetourFailureReason::Transient;
        ReleaseSRWLockExclusive(&g_hookMutex);
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "Nearby +-1.75GB VirtualAlloc trampoline failed");
        return false;
    }

    uint8_t* relayStub  = trampMem + 256;
    uint8_t* relayWrite = relayStub;
    WriteAbsJmp(relayWrite, reinterpret_cast<uintptr_t>(detourFn));

    const intptr_t relToRelay = reinterpret_cast<intptr_t>(relayStub) - reinterpret_cast<intptr_t>(target + 5);
    if (relToRelay < INT32_MIN || relToRelay > INT32_MAX) {
        VirtualFree(trampMem, 0, MEM_RELEASE);
        outSlot.lastFailReason = DetourFailureReason::PermanentUnsupported;
        ReleaseSRWLockExclusive(&g_hookMutex);
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "Relay stub outside rel32 window");
        return false;
    }

    uint8_t prefix16[16]{};
    uint8_t snap[32]{};
    size_t copied = 0;

    ScopedThreadTransaction tx;
    bool frozenAndStaged = false;
    for (int attempt = 0; attempt < 12; ++attempt) {
        if (!tx.FreezeAllOtherThreads()) {
            Sleep(1);
            continue;
        }

        // Capture ONE immutable aligned prefix + 32-byte entrypoint snapshot AFTER all sibling threads are frozen!
        const uintptr_t base16 = targetAddr & ~uintptr_t(15u);
        if (off16 > 0) {
            std::memcpy(prefix16, reinterpret_cast<const void*>(base16), off16);
        }
        std::memcpy(snap, target, sizeof(snap));

        if (!BuildTrampolineFromSnapshot(target, snap, trampMem, outSlot, copied, errBuf, errCap)) {
            tx.ResumeAll();
            VirtualFree(trampMem, 0, MEM_RELEASE);
            outSlot.lastFailReason = DetourFailureReason::PermanentUnsupported;
            ReleaseSRWLockExclusive(&g_hookMutex);
            return false;
        }

        if (tx.StageFromFrozen(
                reinterpret_cast<uintptr_t>(target),
                copied,
                reinterpret_cast<uintptr_t>(trampMem),
                outSlot.origOffsets,
                outSlot.trampOffsets,
                outSlot.instCount))
        {
            frozenAndStaged = true;
            break;
        }

        tx.ResumeAll();
        Sleep(1);
    }

    if (!frozenAndStaged) {
        VirtualFree(trampMem, 0, MEM_RELEASE);
        outSlot.lastFailReason = DetourFailureReason::Transient;
        ReleaseSRWLockExclusive(&g_hookMutex);
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "Thread freeze/RIP staging failed");
        return false;
    }

    g_lastTestRelocStats.stagedCount = tx.StagedCount();

    // Optional deterministic test hook right AFTER snapshot capture and BEFORE BuildAtomicPatch5FromSnapshot!
    if (auto snapCb = g_testAfterSnapCb.exchange(nullptr, std::memory_order_acq_rel)) {
        snapCb(target, g_testAfterSnapCtx.load(std::memory_order_acquire));
    }

    uint8_t newBytes[16]{};
    std::memcpy(newBytes, snap, copied);
    newBytes[0] = 0xE9;
    int32_t rel32 = static_cast<int32_t>(relToRelay);
    std::memcpy(newBytes + 1, &rel32, 4);

    // Build single-instruction aligned hardware-atomic CAS descriptor strictly from `(prefix16, snap)` (zero live re-read!).
    AtomicPatchDesc patchDesc{};
    if (!BuildAtomicPatch5FromSnapshot(target, prefix16, off16, snap, newBytes, copied, patchDesc)) {
        tx.ResumeAll();
        VirtualFree(trampMem, 0, MEM_RELEASE);
        outSlot.lastFailReason = DetourFailureReason::PermanentUnsupported;
        ReleaseSRWLockExclusive(&g_hookMutex);
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "Unsupported atomic CAS alignment");
        return false;
    }

    // Lock trampoline page to RX BEFORE opening the atomic publish gate.
    void* const prevOrig = outOrigFn->load(std::memory_order_acquire);
    DWORD oldTrampProt = 0;
    VirtualProtect(trampMem, 4096, PAGE_EXECUTE_READ, &oldTrampProt);
    FlushInstructionCache(GetCurrentProcess(), trampMem, 512);

    DWORD oldProt = 0;
    if (!VirtualProtect(patchDesc.base, patchDesc.protLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        tx.ResumeAll();
        VirtualFree(trampMem, 0, MEM_RELEASE);
        outSlot.lastFailReason = DetourFailureReason::Transient;
        ReleaseSRWLockExclusive(&g_hookMutex);
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "VirtualProtect failed (%lu)", GetLastError());
        return false;
    }

    // Lock-free publication gate: mutually exclusive with caller cancellation/shutdown right at the exact
    // point of publishing `*outOrigFn` and patching `target` (safe under frozen sibling threads — zero locks!).
    struct ScopedPublishGate {
        const DetourPublishGate* gate = nullptr;
        bool entered = false;
        explicit ScopedPublishGate(const DetourPublishGate* g) : gate(g) {}
        bool Enter() {
            if (!gate || !gate->tryEnter) return true;
            entered = gate->tryEnter(gate->ctx);
            return entered;
        }
        void Leave() {
            if (entered && gate && gate->leave) {
                gate->leave(gate->ctx);
                entered = false;
            }
        }
        ~ScopedPublishGate() { Leave(); }
    } pubGuard(publishGate);

    if (!pubGuard.Enter()) {
        DWORD dummyProt = 0;
        VirtualProtect(patchDesc.base, patchDesc.protLen, oldProt, &dummyProt);
        tx.ResumeAll();
        VirtualFree(trampMem, 0, MEM_RELEASE);
        outSlot.lastFailReason = DetourFailureReason::Transient;
        ReleaseSRWLockExclusive(&g_hookMutex);
        if (errBuf && errCap) std::snprintf(errBuf, errCap, "Detour publication cancelled by publish gate");
        return false;
    }

    outOrigFn->store(trampMem, std::memory_order_seq_cst);

    // Optional deterministic test fault injection right before atomic CAS!
    if (auto cb = g_testBeforeCasCb.exchange(nullptr, std::memory_order_acq_rel)) {
        cb(target, g_testBeforeCasCtx.load(std::memory_order_acquire));
    }

    // Perform single-instruction atomic CAS FIRST while sibling threads are frozen and BEFORE any SetThreadContext,
    // so CAS failure leaves every thread's RIP completely undisturbed!
    if (!AtomicCompareExchangePatch(patchDesc, true)) {
        DWORD dummyProt = 0;
        VirtualProtect(patchDesc.base, patchDesc.protLen, oldProt, &dummyProt);
        outOrigFn->store(prevOrig, std::memory_order_seq_cst);
        pubGuard.Leave();
        tx.ResumeAll();
        VirtualFree(trampMem, 0, MEM_RELEASE);
        outSlot.lastFailReason = DetourFailureReason::Transient;
        ReleaseSRWLockExclusive(&g_hookMutex);
        if (errBuf && errCap) {
            std::snprintf(errBuf, errCap, "Concurrent entrypoint modification detected during atomic CAS");
        }
        return false;
    }

    g_lastTestRelocStats.targetPublished = true;

    // Optional deterministic test fault injection right AFTER target CAS succeeds and BEFORE RIP relocations!
    if (auto afterCb = g_testAfterCasCb.exchange(nullptr, std::memory_order_acq_rel)) {
        afterCb(target, g_testAfterCasCtx.load(std::memory_order_acquire));
    }

    // Target is patched under frozen threads; now apply staged RIP relocations.
    const int failCtxAtIdx = g_testFailSetThreadCtxAtIdx.exchange(-1, std::memory_order_acq_rel);
    size_t appliedRelocs = 0;
    if (!tx.CommitRelocations(failCtxAtIdx, appliedRelocs)) {
        g_lastTestRelocStats.appliedBeforeFail = appliedRelocs;

        // Single-instruction hardware-atomic ownership-checked rollback of target BEFORE rolling back thread RIPs!
        const bool targetRestored = AtomicCompareExchangePatch(patchDesc, false);
        g_lastTestRelocStats.targetRestored = targetRestored;

        if (targetRestored) {
            g_lastTestRelocStats.rolledBackCount = tx.RollbackAppliedRelocations(appliedRelocs);
        }
        DWORD dummyProt = 0;
        VirtualProtect(patchDesc.base, patchDesc.protLen, oldProt, &dummyProt);
        FlushInstructionCache(GetCurrentProcess(), patchDesc.base, patchDesc.protLen);

        // Because a thread created after `CreateToolhelp32Snapshot` could have entered `relay` while `target`
        // pointed to `relay`, NEVER VirtualFree `trampMem` and NEVER clear `*outOrigFn` once `target` was published!
        g_lastTestRelocStats.trampolineRetained = true;
        std::memcpy(outSlot.origBytes, snap, copied);
        std::memcpy(outSlot.patchedBytes, newBytes, copied);
        outSlot.patchBase      = patchDesc.base;
        outSlot.patchProtLen   = patchDesc.protLen;
        outSlot.patchMode      = patchDesc.mode;
        outSlot.origEntryLo    = patchDesc.origLo;
        outSlot.origEntryHi    = patchDesc.origHi;
        outSlot.patchedEntryLo = patchDesc.patchLo;
        outSlot.patchedEntryHi = patchDesc.patchHi;
        outSlot.target         = target;
        outSlot.detour         = detourFn;
        outSlot.trampoline     = trampMem;
        outSlot.patchLen       = static_cast<uint32_t>(copied);
        outSlot.slotRetired.store(true, std::memory_order_release);

        const bool cleanRestore = targetRestored && !tx.RollbackFailed();
        if (cleanRestore) {
            // Entry & all frozen RIPs restored cleanly; keep trampoline & retire thunk slot, while allowing `target` retry.
            outSlot.lastFailReason = DetourFailureReason::Transient;
        } else {
            // Entry ownership lost or RIP rollback failed: quarantine both slot AND `target` permanently!
            outSlot.chainedCannotFree.store(true, std::memory_order_release);
            outSlot.quarantined.store(true, std::memory_order_release);
            outSlot.lastFailReason = DetourFailureReason::PermanentUnsupported;
            g_installedTargets.push_back(target);
        }
        pubGuard.Leave();
        tx.ResumeAll();
        ReleaseSRWLockExclusive(&g_hookMutex);
        if (errBuf && errCap) {
            std::snprintf(errBuf, errCap,
                cleanRestore ? "CommitRelocations failed (entry restored, published trampoline retained)"
                             : "CommitRelocations failed (published slot and target quarantined)");
        }
        return false;
    }

    std::memcpy(outSlot.origBytes, snap, copied);
    std::memcpy(outSlot.patchedBytes, newBytes, copied);
    outSlot.patchBase      = patchDesc.base;
    outSlot.patchProtLen   = patchDesc.protLen;
    outSlot.patchMode      = patchDesc.mode;
    outSlot.origEntryLo    = patchDesc.origLo;
    outSlot.origEntryHi    = patchDesc.origHi;
    outSlot.patchedEntryLo = patchDesc.patchLo;
    outSlot.patchedEntryHi = patchDesc.patchHi;

    DWORD dummy = 0;
    VirtualProtect(patchDesc.base, patchDesc.protLen, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), patchDesc.base, patchDesc.protLen);
    pubGuard.Leave();
    tx.ResumeAll();

    outSlot.target         = target;
    outSlot.detour         = detourFn;
    outSlot.trampoline     = trampMem;
    outSlot.patchLen       = static_cast<uint32_t>(copied);
    outSlot.lastFailReason = DetourFailureReason::None;
    outSlot.installed.store(true, std::memory_order_release);
    g_installedTargets.push_back(target);

    ReleaseSRWLockExclusive(&g_hookMutex);
    return true;
}

bool InstallDetour(
    void*                    rawTarget,
    void*                    detourFn,
    DetourSlot&              outSlot,
    void**                   outOrigFn,
    char*                    errBuf,
    size_t                   errCap,
    const DetourPublishGate* publishGate)
{
    if (!outOrigFn) return false;
    static_assert(sizeof(std::atomic<void*>) == sizeof(void*), "atomic<void*> layout mismatch");
    static_assert(alignof(std::atomic<void*>) == alignof(void*), "atomic<void*> alignment mismatch");
    return InstallDetour(
        rawTarget, detourFn, outSlot, reinterpret_cast<std::atomic<void*>*>(outOrigFn), errBuf, errCap, publishGate);
}

bool RemoveDetour(DetourSlot& slot) {
    AcquireSRWLockExclusive(&g_hookMutex);
    if (!slot.installed.load(std::memory_order_acquire) || !slot.target || slot.patchLen == 0) {
        ReleaseSRWLockExclusive(&g_hookMutex);
        return false;
    }

    ScopedThreadTransaction tx;
    bool frozenClean = false;
    for (int attempt = 0; attempt < 12; ++attempt) {
        if (!tx.FreezeAllOtherThreads()) {
            Sleep(1);
            continue;
        }
        const bool trampFree = tx.CheckNoneInsideFrozen(
            reinterpret_cast<uintptr_t>(slot.trampoline),
            slot.trampSize ? slot.trampSize : 256);
        const bool targetFree = tx.CheckNoneInsideFrozen(
            reinterpret_cast<uintptr_t>(slot.target),
            slot.patchLen);
        if (trampFree && targetFree) {
            frozenClean = true;
            break;
        }
        tx.ResumeAll();
        Sleep(1);
    }

    if (!frozenClean) {
        slot.chainedCannotFree.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_hookMutex);
        return false;
    }

    AtomicPatchDesc patchDesc{};
    patchDesc.base    = slot.patchBase ? slot.patchBase : slot.target;
    patchDesc.protLen = slot.patchProtLen ? slot.patchProtLen : std::max<size_t>(slot.patchLen, 8);
    patchDesc.mode    = slot.patchMode;
    patchDesc.origLo  = slot.origEntryLo;
    patchDesc.origHi  = slot.origEntryHi;
    patchDesc.patchLo = slot.patchedEntryLo;
    patchDesc.patchHi = slot.patchedEntryHi;

    DWORD oldProt = 0;
    if (!VirtualProtect(patchDesc.base, patchDesc.protLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        tx.ResumeAll();
        ReleaseSRWLockExclusive(&g_hookMutex);
        return false;
    }

    // Verify ownership AFTER freezing all sibling threads, restoring via single-instruction atomic CAS!
    const bool restored = AtomicCompareExchangePatch(patchDesc, false);

    DWORD dummy = 0;
    VirtualProtect(patchDesc.base, patchDesc.protLen, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), patchDesc.base, patchDesc.protLen);
    tx.ResumeAll();

    if (!restored) {
        slot.chainedCannotFree.store(true, std::memory_order_release);
        slot.installed.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_hookMutex);
        return false;
    }

    for (auto it = g_installedTargets.begin(); it != g_installedTargets.end(); ++it) {
        if (*it == slot.target) {
            g_installedTargets.erase(it);
            break;
        }
    }

    // Never VirtualFree a published trampoline page: guarantees 0 UAF for any residual readers!
    slot.installed.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_hookMutex);
    return true;
}

} // namespace uecap::hook
