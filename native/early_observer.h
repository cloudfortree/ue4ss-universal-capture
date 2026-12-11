#pragma once

#include "minhook_lite.h"

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace uecap {

class CaptureManager;

enum class GraphicsObserverMode : int {
    ArmedWaiting         = 0,
    EarlyCreationObserved= 1,
    LateAttachFallback   = 2
};

enum class AudioObserverMode : int {
    ArmedWaiting         = 0,
    EarlyWasapiObserved  = 1,
    UnprovenLateAttach   = 2
};

struct ObservedAudioStreamInfo {
    uint64_t qpcUs              = 0;
    uint32_t sampleRate         = 0;
    uint16_t channels           = 0;
    uint16_t bitsPerSample      = 0;
    uint16_t blockAlign         = 0;
    uint32_t channelMask        = 0;
    uint32_t streamFlags        = 0;
    int64_t  bufferDuration100ns= 0;
    int64_t  periodicity100ns   = 0;
    bool     isFloat            = false;
    bool     isSharedLowLatency = false;
    bool     isLoopback         = false;
};

struct LateFallbackProbeState;

using PFN_Present             = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_Present1            = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using PFN_ResizeBuffers       = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PFN_ResizeBuffers1      = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);
using PFN_SetColorSpace1      = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);
using PFN_CreateSwapChain     = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using PFN_CreateSwapChainHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using PFN_CreateSwapChainCore = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
using PFN_CreateSwapChainComp = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
using PFN_CreateCommandQueue  = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PFN_QueueSignal         = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);

enum class LazyExportArmState : uint8_t {
    Unarmed     = 0,
    Armed       = 1,
    Unsupported = 2
};

class EarlyObserver {
public:
    static EarlyObserver& Instance();

    // Non-intrusive startup hook arming (safe at +3 ms inside `start_mod()`):
    //   - Zero dummy D3D11/D3D12 device, SwapChain, or HWND creation;
    //   - Zero `CoInitializeEx` on the calling host thread;
    //   - Arms DXGI/D3D11/D3D12 creation entrypoints, KernelBase!LoadLibraryExW post-load hook for late-loaded
    //     system graphics/audio DLLs, and WASAPI CoCreateInstance/ActivateAudioInterfaceAsync pass-through observers.
    bool ArmCreationObservers(CaptureManager* mgr, std::string& outDiag);

    // Late-attach fallback vtable probe executed strictly on an isolated short-lived worker thread
    // backed by heap `std::shared_ptr<LateFallbackProbeState>` (zero stack UAF on timeout!).
    bool RunIsolatedLateAttachFallback(
        CaptureManager* mgr,
        bool            markAsUnprovenLate,
        std::string&    outDiag,
        uint32_t        timeoutMs = 15000);

    // Non-blocking cancellation of any in-flight late-attach fallback probe; immediately unblocks
    // `RunIsolatedLateAttachFallback` waiters (such as `WorkerThreadProc`) and bumps the probe generation
    // under `m_probeMu` so no stale probe can publish vtable hooks after this returns.
    void EnableLateProbes(CaptureManager* mgr);
    void RequestCancelActiveLateProbe();

    // Cancels any in-flight late-attach fallback worker and waits up to `waitMs` for clean exit.
    // Returns true if no worker remains active; if wedged past `waitMs`, heap state stays pinned & cancelled (0 UAF).
    bool CancelAndDrainLateProbe(uint32_t waitMs);

    // Test hook: inject simulated worker delay (ms) into `IsolatedLateFallbackThreadProc` for timeout/reentry tests.
    void SetTestLateProbeDelayMs(uint32_t delayMs) { m_testLateProbeDelayMs.store(delayMs, std::memory_order_release); }
    void SetTestLateProbeBarriers(HANDLE preRegReached, HANDLE preRegHold, HANDLE inBindComReached, HANDLE inBindComHold);
    void SetTestShortCircuitExcludedAudioAsync(bool enable) { m_testShortCircuitExcludedAudioAsync.store(enable, std::memory_order_release); }
    bool ShouldShortCircuitExcludedAudioAsyncForTest() const { return m_testShortCircuitExcludedAudioAsync.load(std::memory_order_acquire); }
    void NotifyExcludedAudioAsyncObserved() { m_excludedAudioAsyncCount.fetch_add(1, std::memory_order_acq_rel); }
    uint32_t GetExcludedAudioAsyncCount() const { return m_excludedAudioAsyncCount.load(std::memory_order_acquire); }
    void SetTestActivateAudioAsyncBackend(void* fn) { m_testActivateAudioAsyncBackend.store(fn, std::memory_order_release); }
    void* GetTestActivateAudioAsyncBackendRaw() const { return m_testActivateAudioAsyncBackend.load(std::memory_order_acquire); }
    void SetTestD3d12Slot0HoldBarriers(HANDLE enteredEvt, HANDLE holdEvt);
    void WaitTestD3d12Slot0HoldIfArmed() const;
    bool QueryD3d12CreateSlotTestInfo(uint32_t& outCount, bool& outSlot0Retired, bool& outSlot1Installed, void*& outOrig0, void*& outOrig1) const;
    HRESULT InvokeD3d12CreateSlot0ForTest(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** ppDevice);
    bool IsLateProbeActive() const;
    bool IsLateProbeDraining() const { return IsLateProbeActive(); }
    uint64_t GetProbeGeneration() const { return m_probeGeneration.load(std::memory_order_acquire); }
    uint64_t GetLastCompletedProbeGeneration() const { return m_lastCompletedProbeGen.load(std::memory_order_acquire); }
    uint64_t GetCancelledProbeCount() const { return m_cancelledProbeCount.load(std::memory_order_acquire); }
    uint32_t GetObservedD3d11DeviceCount() const { return m_observedD3d11Devices.load(std::memory_order_acquire); }
    uint32_t GetObservedD3d12DeviceCount() const { return m_observedD3d12Devices.load(std::memory_order_acquire); }
    uint32_t GetObservedD3d12QueueCount() const { return m_observedD3d12Queues.load(std::memory_order_acquire); }
    void NotifyD3d11DeviceObserved() { m_observedD3d11Devices.fetch_add(1, std::memory_order_acq_rel); }
    void NotifyD3d12DeviceObserved() { m_observedD3d12Devices.fetch_add(1, std::memory_order_acq_rel); }
    void NotifyD3d12QueueObserved()  { m_observedD3d12Queues.fetch_add(1, std::memory_order_acq_rel); }

    // Called opportunistically from creation hooks & LoadLibraryExW once d3d12/d3d11/combase/mmdevapi load.
    bool HasUnarmedLoadedSystemModule() const;
    void TryArmLazySystemCreationHooks();

    // Multi-vtable binding helpers called when real Factory/Device/Queue/SwapChain/WASAPI objects are observed.
    void BindFactoryVtable(IUnknown* factoryObj);
    void BindD3D12DeviceVtable(ID3D12Device* dev);
    void BindD3D12QueueVtable(ID3D12CommandQueue* queue);
    void BindSwapChainVtable(IDXGISwapChain* sc);
    void BindMMDeviceEnumeratorVtable(IMMDeviceEnumerator* enumerator);
    void BindMMDeviceCollectionVtable(IMMDeviceCollection* coll);
    void BindMMDeviceVtable(IMMDevice* device);
    void BindAudioClientVtable(IAudioClient* client);
    void BindAudioRenderClientVtable(IAudioRenderClient* renderClient);
    void BindAudioClockVtable(IAudioClock* audioClock);

    // Cancels late probe and bypasses all append-only detours safely during `CaptureManager::Shutdown()`.
    // Returns true iff any in-flight late-attach fallback probe exited cleanly within `drainTimeoutMs`.
    bool ShutdownAndBypass(uint32_t drainTimeoutMs = 5000);

    void RecordObservedAudioStream(const ObservedAudioStreamInfo& info);
    void MarkAudioUnprovenLateIfUnseen();

    bool HasAnyGraphicsObserverArmed() const { return m_creationArmed.load(std::memory_order_acquire) || HasSwapChainHooks(); }
    bool HasSwapChainHooks() const { return m_presentHooks.HasAnyInstalled(); }
    bool HasQueueSignalHooks() const { return m_queueSignalHooks.HasAnyInstalled(); }
    bool HasObservedFirstGraphicsCreation() const { return m_firstSwapChainObserved.load(std::memory_order_acquire); }
    uint32_t GetObservedAudioStreamCount() const { return m_observedRenderAudioStreams.load(std::memory_order_acquire); }
    GraphicsObserverMode GetGraphicsObserverMode() const { return m_gfxMode.load(std::memory_order_acquire); }
    AudioObserverMode    GetAudioObserverMode() const { return m_audMode.load(std::memory_order_acquire); }
    const char* GetGraphicsObserverModeName() const;
    const char* GetAudioObserverModeName() const;
    std::vector<ObservedAudioStreamInfo> GetObservedAudioStreamsSnapshot() const;

    CaptureManager* Manager() const { return m_mgr.load(std::memory_order_acquire); }

    // Internal thunk accessors
    using PFN_LoadLibraryExW          = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
    using PFN_CreateDXGIFactory       = HRESULT(WINAPI*)(REFIID, void**);
    using PFN_CreateDXGIFactory2      = HRESULT(WINAPI*)(UINT, REFIID, void**);
    using PFN_D3D12CreateDevice       = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    using PFN_D3D11CreateDevice       = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
    using PFN_D3D11CreateDevAndSc     = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
    using PFN_CoCreateInstance        = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
    using PFN_ActivateAudioAsync      = HRESULT(WINAPI*)(LPCWSTR, REFIID, PROPVARIANT*, IActivateAudioInterfaceCompletionHandler*, IActivateAudioInterfaceAsyncOperation**);
    using PFN_EnumAudioEndpoints      = HRESULT(STDMETHODCALLTYPE*)(IMMDeviceEnumerator*, EDataFlow, DWORD, IMMDeviceCollection**);
    using PFN_CollectionItem          = HRESULT(STDMETHODCALLTYPE*)(IMMDeviceCollection*, UINT, IMMDevice**);
    using PFN_GetDefaultAudioEndpoint = HRESULT(STDMETHODCALLTYPE*)(IMMDeviceEnumerator*, EDataFlow, ERole, IMMDevice**);
    using PFN_GetDevice               = HRESULT(STDMETHODCALLTYPE*)(IMMDeviceEnumerator*, LPCWSTR, IMMDevice**);
    using PFN_MMDeviceActivate        = HRESULT(STDMETHODCALLTYPE*)(IMMDevice*, REFIID, DWORD, PROPVARIANT*, void**);
    using PFN_AudioClientInitialize   = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME, REFERENCE_TIME, const WAVEFORMATEX*, LPCGUID);
    using PFN_AudioClientInitShared   = HRESULT(STDMETHODCALLTYPE*)(IAudioClient3*, DWORD, UINT32, const WAVEFORMATEX*, LPCGUID);
    using PFN_AudioClientRelease      = ULONG(STDMETHODCALLTYPE*)(IUnknown*);
    using PFN_AudioClientGetBufSize   = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, UINT32*);
    using PFN_AudioClientGetPadding   = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, UINT32*);
    using PFN_AudioClientStart        = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*);
    using PFN_AudioClientStop         = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*);
    using PFN_AudioClientReset        = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*);
    using PFN_AudioClientSetEvent     = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, HANDLE);
    using PFN_AudioClientGetService   = HRESULT(STDMETHODCALLTYPE*)(IAudioClient*, REFIID, void**);
    using PFN_RenderClientGetBuffer   = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, BYTE**);
    using PFN_RenderClientReleaseBuf  = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, DWORD);
    using PFN_AudioClockGetFreq       = HRESULT(STDMETHODCALLTYPE*)(IAudioClock*, UINT64*);
    using PFN_AudioClockGetPos        = HRESULT(STDMETHODCALLTYPE*)(IAudioClock*, UINT64*, UINT64*);

    hook::MultiDetourGroup<PFN_LoadLibraryExW, 4>          m_loadLibraryExWHooks;
    hook::MultiDetourGroup<PFN_CreateDXGIFactory, 4>       m_createFacHooks;
    hook::MultiDetourGroup<PFN_CreateDXGIFactory, 4>       m_createFac1Hooks;
    hook::MultiDetourGroup<PFN_CreateDXGIFactory2, 4>      m_createFac2Hooks;
    hook::MultiDetourGroup<PFN_D3D12CreateDevice, 4>       m_d3d12CreateHooks;
    hook::MultiDetourGroup<PFN_D3D11CreateDevice, 4>       m_d3d11CreateHooks;
    hook::MultiDetourGroup<PFN_D3D11CreateDevAndSc, 4>     m_d3d11CreateAndScHooks;
    hook::MultiDetourGroup<PFN_CoCreateInstance, 4>        m_coCreateHooks;
    hook::MultiDetourGroup<PFN_ActivateAudioAsync, 4>      m_activateAudioAsyncHooks;

    std::atomic<bool>    m_allLazyHooksArmed{ false };
    std::atomic<uint8_t> m_stateCreateFac{ 0 };
    std::atomic<uint8_t> m_stateCreateFac1{ 0 };
    std::atomic<uint8_t> m_stateCreateFac2{ 0 };
    std::atomic<uint8_t> m_stateD3d12Create{ 0 };
    std::atomic<uint8_t> m_stateD3d11Create{ 0 };
    std::atomic<uint8_t> m_stateD3d11CreateAndSc{ 0 };
    std::atomic<uint8_t> m_stateCoCreate{ 0 };
    std::atomic<uint8_t> m_stateActivateAudioAsync{ 0 };

    hook::MultiDetourGroup<PFN_CreateSwapChain, 8>         m_createScHooks;
    hook::MultiDetourGroup<PFN_CreateSwapChainHwnd, 8>     m_createScHwndHooks;
    hook::MultiDetourGroup<PFN_CreateSwapChainCore, 8>     m_createScCoreHooks;
    hook::MultiDetourGroup<PFN_CreateSwapChainComp, 8>     m_createScCompHooks;
    hook::MultiDetourGroup<PFN_CreateCommandQueue, 8>      m_createCmdQueueHooks;
    hook::MultiDetourGroup<PFN_ExecuteCommandLists, 8>     m_execCmdListsHooks;
    hook::MultiDetourGroup<PFN_QueueSignal, 8>             m_queueSignalHooks;
    hook::MultiDetourGroup<PFN_Present, 8>                 m_presentHooks;
    hook::MultiDetourGroup<PFN_Present1, 8>                m_present1Hooks;
    hook::MultiDetourGroup<PFN_ResizeBuffers, 8>           m_resizeHooks;
    hook::MultiDetourGroup<PFN_ResizeBuffers1, 8>          m_resize1Hooks;
    hook::MultiDetourGroup<PFN_SetColorSpace1, 8>          m_setCs1Hooks;

    hook::MultiDetourGroup<PFN_EnumAudioEndpoints, 8>      m_enumEndpointsHooks;
    hook::MultiDetourGroup<PFN_CollectionItem, 8>          m_collectionItemHooks;
    hook::MultiDetourGroup<PFN_GetDefaultAudioEndpoint, 8> m_getDefaultEndpointHooks;
    hook::MultiDetourGroup<PFN_GetDevice, 8>               m_getDeviceHooks;
    hook::MultiDetourGroup<PFN_MMDeviceActivate, 8>        m_mmDeviceActivateHooks;
    hook::MultiDetourGroup<PFN_AudioClientInitialize, 8>   m_audioInitHooks;
    hook::MultiDetourGroup<PFN_AudioClientInitShared, 8>   m_audioInitSharedHooks;
    hook::MultiDetourGroup<PFN_AudioClientRelease, 8>      m_audioReleaseHooks;
    hook::MultiDetourGroup<PFN_AudioClientGetBufSize, 8>   m_audioGetBufSizeHooks;
    hook::MultiDetourGroup<PFN_AudioClientGetPadding, 8>   m_audioGetPaddingHooks;
    hook::MultiDetourGroup<PFN_AudioClientStart, 8>        m_audioStartHooks;
    hook::MultiDetourGroup<PFN_AudioClientStop, 8>         m_audioStopHooks;
    hook::MultiDetourGroup<PFN_AudioClientReset, 8>        m_audioResetHooks;
    hook::MultiDetourGroup<PFN_AudioClientSetEvent, 8>     m_audioSetEventHooks;
    hook::MultiDetourGroup<PFN_AudioClientGetService, 8>   m_audioGetServiceHooks;
    hook::MultiDetourGroup<PFN_RenderClientGetBuffer, 8>   m_renderGetBufferHooks;
    hook::MultiDetourGroup<PFN_RenderClientReleaseBuf, 8>  m_renderReleaseBufHooks;
    hook::MultiDetourGroup<PFN_AudioClockGetFreq, 8>       m_clockGetFreqHooks;
    hook::MultiDetourGroup<PFN_AudioClockGetPos, 8>        m_clockGetPosHooks;

    void NotifyFirstSwapChainObservedFromCreation();
    void RegisterKnownRenderClient(IAudioClient* client);
    bool IsKnownOrVerifiedRenderClient(IAudioClient* client) const;
    void RecordProbeCompletedGeneration(uint64_t gen) { m_lastCompletedProbeGen.store(gen, std::memory_order_release); }
    void IncrementCancelledProbeCount() { m_cancelledProbeCount.fetch_add(1, std::memory_order_acq_rel); }
    bool TryEnterGraphicsBindCommit();
    void LeaveGraphicsBindCommit();

private:
    EarlyObserver() = default;

    void UpdateDxgiModuleRange(HMODULE hDxgi);
    bool CanCommitGraphicsBindLocked() const;
    bool TryEnterGraphicsPublishGate();
    void LeaveGraphicsPublishGate();
    static bool StaticTryEnterGraphicsPublishGate(void* ctx);
    static void StaticLeaveGraphicsPublishGate(void* ctx);
    template <typename FnSig, size_t kCap>
    bool TryArmExportGroupLocked(
        HMODULE                              hMod,
        const char*                          symName,
        hook::MultiDetourGroup<FnSig, kCap>& group,
        void* const (&thunks)[kCap],
        std::atomic<uint8_t>&                stateAtom);
    void RecomputeAllLazyHooksArmedLocked();

    std::atomic<CaptureManager*>      m_mgr{ nullptr };
    SRWLOCK                           m_armLock = SRWLOCK_INIT;
    std::atomic<uint32_t>             m_globalPublishGate{ 0 };
    mutable std::mutex                m_bindCommitMu;
    std::condition_variable           m_bindCommitCv;
    uint32_t                          m_activeBindCommits = 0;
    std::atomic<bool>                 m_creationArmed{ false };
    std::atomic<bool>                 m_firstSwapChainObserved{ false };
    std::atomic<GraphicsObserverMode> m_gfxMode{ GraphicsObserverMode::ArmedWaiting };
    std::atomic<AudioObserverMode>    m_audMode{ AudioObserverMode::ArmedWaiting };
    std::atomic<uint32_t>             m_observedRenderAudioStreams{ 0 };
    std::atomic<uint32_t>             m_observedD3d11Devices{ 0 };
    std::atomic<uint32_t>             m_observedD3d12Devices{ 0 };
    std::atomic<uint32_t>             m_observedD3d12Queues{ 0 };
    std::atomic<uint32_t>             m_excludedAudioAsyncCount{ 0 };
    std::atomic<bool>                 m_testShortCircuitExcludedAudioAsync{ false };
    std::atomic<void*>                m_testActivateAudioAsyncBackend{ nullptr };
    std::atomic<uint32_t>             m_testLateProbeDelayMs{ 0 };
    std::atomic<HANDLE>               m_testPreRegisterReachedEvt{ nullptr };
    std::atomic<HANDLE>               m_testPreRegisterHoldEvt{ nullptr };
    std::atomic<HANDLE>               m_testInBindComReachedEvt{ nullptr };
    std::atomic<HANDLE>               m_testInBindComHoldEvt{ nullptr };
    std::atomic<HANDLE>               m_testD3d12Slot0EnteredEvt{ nullptr };
    std::atomic<HANDLE>               m_testD3d12Slot0HoldEvt{ nullptr };
    std::atomic<uint64_t>             m_probeGeneration{ 0 };
    std::atomic<uint64_t>             m_lastCompletedProbeGen{ 0 };
    std::atomic<uint64_t>             m_cancelledProbeCount{ 0 };

    mutable std::mutex                      m_probeMu;
    bool                                    m_acceptingLateProbes = true;
    std::shared_ptr<LateFallbackProbeState> m_activeLateProbe;

    mutable SRWLOCK                      m_audioLogLock = SRWLOCK_INIT;
    std::vector<ObservedAudioStreamInfo> m_observedAudioStreams;
    std::vector<const void*>             m_knownRenderClients;
};

} // namespace uecap
