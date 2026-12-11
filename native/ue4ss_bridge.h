#pragma once

#if defined(UECAP_ABI_PROFILE_HEADER)
#include UECAP_ABI_PROFILE_HEADER
#else
#include "abi_profiles/ue4ss_v3_msvc143_md.h"
#endif

#include "engine_gt_controller.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string>

namespace uecap {

struct Ue4ssHostAbiCheckResult {
    bool        loadAbiOk                = false;
    bool        level2ReflectionOk       = false;
    bool        hasRegisterOnUnrealInit  = false;
    bool        hasIsUe4ssInitialized    = false;
    uint32_t    verifiedVtableSlots      = 0;
    int         bridgeLevel              = 0; // 0 = rejected/none, 1 = native-only, 2 = full engine reflection bridge
    std::string abiProfile               = abi::kAbiProfileName;
    std::string detail;
};

// Pure read-only PE file analyzer using the EXACT same host ABI verification rules as `start_mod()`.
// Never maps or executes code from `ue4ssDllPath`; zero mock exemptions!
Ue4ssHostAbiCheckResult VerifyUe4ssPeFileOffline(const wchar_t* ue4ssDllPath);

// Manages the live UE4SS C++ Mod instance (`start_mod` / `uninstall_mod`), runtime ABI gating,
// GameThread callback lifecycle (`Register*Callback` + `UnregisterCallback(id)` drain + self-uninstall
// anti-deadlock + quarantine on failed drain), and GameThread-only Unreal reflection adapter.
class Ue4ssBridge {
public:
    static Ue4ssBridge& Instance();

    // Called from exported `start_mod()` (passing caller's `_ReturnAddress()`).
    void* StartMod(const void* callerRetAddr);

    // Called from exported `uninstall_mod(void* modPtr)`.
    void UninstallMod(void* modPtr);

    // Query bridge state for `CaptureManager` status/gating.
    bool IsUe4ssHostLoaded() const { return m_hostLoaded.load(std::memory_order_acquire); }
    int  GetBridgeLevel() const { return m_bridgeLevel.load(std::memory_order_acquire); }
    bool IsUnrealInitialized() const;
    bool IsInActiveCallback() const;
    bool IsCurrentThreadGameThread() const;
    bool IsCurrentThreadOnGameOrCallback() const;
    std::string GetBridgeDiag() const;

    // Wait for any deferred in-callback teardown worker to finish (for deterministic unit tests).
    bool WaitForDeferredTeardowns(uint32_t timeoutMs);
    bool HasFallbackTeardowns() const;
    void DrainReadyFallbackTeardownsOnWorker();
    // Called from direct `CaptureManager::Shutdown()` to restore/seal/unregister/drain any active UE4SS GT callbacks
    // BEFORE `EngineGtController::ResetAllState()` or backend teardown runs.
    bool PrepareForDirectCaptureShutdown(uint32_t timeoutMs);
    uint32_t GetQuarantinedRuntimeCount() const;
    void SetTestFailDeferredTeardownThread(bool failOnce);
    void SetTestTeardownWaitTimeoutMs(uint32_t timeoutMs);
    void OnDirectShutdownDetached(const std::string& diag);

    // On-demand ProcessEvent hooks for optional CameraSequencerController (zero overhead when disarmed).
    bool SetCamSeqHooksEnabled(bool enabled);
    void SyncCamSeqScriptHooksOnGameThread();
    bool AreCamSeqHooksRegistered() const;

    // For unit/integration tests that drive GameThread ticks via a loaded mock host.
    void PumpAuthoritativeTickForTest(double nowClockSec);

    // Internal callbacks invoked from the derived dynamic-slot vtable / UE4SS hooks.
    void OnUnrealInitInternal(void* modBasePtr);
    void OnDestroyModInternal(void* modBasePtr, uint32_t deleteFlags);

private:
    Ue4ssBridge() = default;
    void ActivateUnrealInitLocked(void* modBasePtr);

    std::atomic<bool> m_hostLoaded{ false };
    std::atomic<int>  m_bridgeLevel{ 0 };
};

} // namespace uecap
