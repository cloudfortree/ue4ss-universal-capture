#include "qpc_clock.h"
#include "early_observer.h"
#include "deterministic_audio.h"
#include "capture_manager.h"

#include <intrin.h>
#include <ksmedia.h>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <cstring>
#include <new>
#include <sstream>

#pragma intrinsic(_ReturnAddress)

namespace uecap {

struct LateFallbackProbeState {
    EarlyObserver*    obs         = nullptr;
    CaptureManager*   mgr         = nullptr;
    uint64_t          generation  = 0;
    uint32_t          testDelayMs = 0;
    std::atomic<bool>     cancelled{ false };
    std::atomic<bool>     finished{ false };
    std::atomic<uint32_t> publishGate{ 0 };
    HANDLE                doneEvt     = nullptr;
    HANDLE            cancelEvt   = nullptr;
    std::mutex        resultMu;
    bool              ok          = false;
    std::string       diag;

    ~LateFallbackProbeState() {
        if (doneEvt) {
            CloseHandle(doneEvt);
            doneEvt = nullptr;
        }
        if (cancelEvt) {
            CloseHandle(cancelEvt);
            cancelEvt = nullptr;
        }
    }
};

namespace {

// Inline GUID constants so zero static `ole32.dll` / `mmdevapi.dll` / `uuid.lib` COM runtime hooks are required.
constexpr GUID kClsidMMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E }
};
constexpr GUID kIidIMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 }
};
constexpr GUID kIidIMMEndpoint = {
    0x1BE09788, 0x6894, 0x4089, { 0x85, 0x86, 0x9A, 0x2A, 0x6C, 0x26, 0x5A, 0xC5 }
};
constexpr GUID kIidIAudioClient = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 }
};
constexpr GUID kIidIAudioClient2 = {
    0x726778CD, 0xF60A, 0x4EDA, { 0x82, 0xDE, 0xE4, 0x76, 0x10, 0xCD, 0x78, 0xAA }
};
constexpr GUID kIidIAudioClient3 = {
    0x7ED4EE07, 0x8E67, 0x4CD4, { 0x8C, 0x1A, 0x2B, 0x7A, 0x59, 0x87, 0xAD, 0x42 }
};
constexpr GUID kIidIAudioRenderClient = {
    0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 }
};
constexpr GUID kIidIAudioClock = {
    0xCD63314F, 0x3FBA, 0x4A1B, { 0x81, 0x2C, 0xEF, 0x96, 0x35, 0x87, 0x28, 0xE7 }
};
constexpr GUID kSubformatIeeeFloat = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 }
};
constexpr GUID kIidIUnknown = {
    0x00000000, 0x0000, 0x0000, { 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 }
};
constexpr GUID kIidIAgileObject = {
    0x94EA2B94, 0xE9CC, 0x49E0, { 0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90 }
};
constexpr GUID kIidIMarshal = {
    0x00000003, 0x0000, 0x0000, { 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 }
};

constexpr uint32_t kPublishSealedBit = 0x80000000u;

bool TryEnterAtomicPublishGate(std::atomic<uint32_t>& gate) {
    uint32_t cur = gate.load(std::memory_order_acquire);
    while ((cur & kPublishSealedBit) == 0u) {
        if (gate.compare_exchange_weak(cur, cur + 1u, std::memory_order_seq_cst, std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

void LeaveAtomicPublishGate(std::atomic<uint32_t>& gate) {
    gate.fetch_sub(1u, std::memory_order_seq_cst);
}

void SealAndDrainAtomicPublishGate(std::atomic<uint32_t>& gate) {
    const uint32_t prev = gate.fetch_or(kPublishSealedBit, std::memory_order_seq_cst);
    if ((prev & ~kPublishSealedBit) != 0u) {
        while ((gate.load(std::memory_order_seq_cst) & ~kPublishSealedBit) != 0u) {
            _mm_pause();
            SwitchToThread();
        }
    }
}

struct ScopedGraphicsBindCommit {
    EarlyObserver& obs;
    bool           entered = false;
    explicit ScopedGraphicsBindCommit(EarlyObserver& o) : obs(o), entered(o.TryEnterGraphicsBindCommit()) {}
    ~ScopedGraphicsBindCommit() {
        if (entered) obs.LeaveGraphicsBindCommit();
    }
};

// Reentry guards (depth counter guarantees TryArmLazySystemCreationHooks NEVER runs inside nested DllMain under Loader Lock!)
thread_local bool                    tl_inIsolatedLateProbe    = false;
thread_local LateFallbackProbeState* tl_activeLateProbeState   = nullptr;
thread_local int                     tl_loadLibraryDepth       = 0;
thread_local bool                    tl_inRenderClientCheck    = false;

bool GuidEq(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

bool IsAudioClientIid(REFIID iid) {
    return GuidEq(iid, kIidIAudioClient) || GuidEq(iid, kIidIAudioClient2) || GuidEq(iid, kIidIAudioClient3);
}

bool ContainsAsciiInsensitiveW(const wchar_t* hay, const wchar_t* needle) {
    if (!hay || !needle || !needle[0]) return false;
    const size_t nLen = std::wcslen(needle);
    for (const wchar_t* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nLen && p[i] && std::towlower(p[i]) == std::towlower(needle[i])) {
            ++i;
        }
        if (i == nLen) return true;
    }
    return false;
}

bool QueryDeviceIsRenderEndpoint(IMMDevice* dev) {
    if (!dev) return false;
    IMMEndpoint* ep = nullptr;
    if (FAILED(dev->QueryInterface(kIidIMMEndpoint, reinterpret_cast<void**>(&ep))) || !ep) {
        return false;
    }
    EDataFlow flow = eAll;
    const HRESULT hr = ep->GetDataFlow(&flow);
    ep->Release();
    return SUCCEEDED(hr) && (flow == eRender);
}

bool IsExcludedAudioInterfacePath(LPCWSTR deviceInterfacePath) {
    if (!deviceInterfacePath) return false;
    // Exclude WASAPI Process Loopback virtual device, microphone/capture interface GUIDs
    // (`DEVINTERFACE_AUDIO_CAPTURE`, `KSCATEGORY_CAPTURE`), and MMDevice eCapture endpoint IDs (`{0.0.1.00000000}.`)!
    if (ContainsAsciiInsensitiveW(deviceInterfacePath, L"Process_Loopback")) return true;
    if (ContainsAsciiInsensitiveW(deviceInterfacePath, L"2EEF81BE-33FA-4800-9670-1CD474972C3F")) return true;
    if (ContainsAsciiInsensitiveW(deviceInterfacePath, L"65E8773D-8F56-11D0-A3B9-00A0C9223196")) return true;
    if (ContainsAsciiInsensitiveW(deviceInterfacePath, L"{0.0.1.00000000}.")) return true;
    return false;
}

bool IsObservableRenderAudioInterfacePath(LPCWSTR deviceInterfacePath) {
    if (!deviceInterfacePath || !deviceInterfacePath[0]) return false;
    if (IsExcludedAudioInterfacePath(deviceInterfacePath)) return false;
    // Positive render-only allowlist for `ActivateAudioInterfaceAsync`:
    //   - DEVINTERFACE_AUDIO_RENDER (`{E6327CAD-DCEC-4949-AE8A-991E976A79D2}`)
    //   - KSCATEGORY_RENDER (`{65E8773E-8F56-11D0-A3B9-00A0C9223196}`)
    //   - MMDevice eRender endpoint ID prefix (`{0.0.0.00000000}.`)
    // Excluded or unrecognized/unknown interface paths return false and pass straight through untouched!
    if (ContainsAsciiInsensitiveW(deviceInterfacePath, L"E6327CAD-DCEC-4949-AE8A-991E976A79D2")) return true;
    if (ContainsAsciiInsensitiveW(deviceInterfacePath, L"65E8773E-8F56-11D0-A3B9-00A0C9223196")) return true;
    if (ContainsAsciiInsensitiveW(deviceInterfacePath, L"{0.0.0.00000000}.")) return true;
    return false;
}

struct ScopedObserverCall {
    CaptureManager* mgr = nullptr;
    bool entered        = false;
    ScopedObserverCall() {
        mgr = EarlyObserver::Instance().Manager();
        if (mgr) {
            mgr->EnterHookCall();
            entered = true;
        }
    }
    void Leave() {
        if (entered && mgr) {
            mgr->LeaveHookCall();
            entered = false;
        }
    }
    ~ScopedObserverCall() { Leave(); }
};

ObservedAudioStreamInfo ParseWaveFormat(
    const WAVEFORMATEX* fmt,
    DWORD               streamFlags,
    int64_t             bufferDuration100ns,
    int64_t             periodicity100ns,
    bool                isSharedLowLatency)
{
    ObservedAudioStreamInfo info{};
    info.qpcUs               = QpcMicroseconds();
    info.streamFlags         = static_cast<uint32_t>(streamFlags);
    info.bufferDuration100ns = bufferDuration100ns;
    info.periodicity100ns    = periodicity100ns;
    info.isSharedLowLatency  = isSharedLowLatency;
    info.isLoopback          = ((streamFlags & AUDCLNT_STREAMFLAGS_LOOPBACK) != 0);
    if (fmt) {
        info.sampleRate    = fmt->nSamplesPerSec;
        info.channels      = fmt->nChannels;
        info.bitsPerSample = fmt->wBitsPerSample;
        info.blockAlign    = fmt->nBlockAlign;
        if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            info.isFloat = true;
        } else if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22) {
            const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
            info.channelMask = ext->dwChannelMask;
            info.isFloat     = GuidEq(ext->SubFormat, kSubformatIeeeFloat);
        }
    }
    return info;
}

// --- Multi-vtable static thunks (8 append-only slots each) ---

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_Present(IDXGISwapChain* sc, UINT syncInterval, UINT flags) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_presentHooks.GetOrig(Idx);
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig ? orig(sc, syncInterval, flags) : E_FAIL;
    }
    return guard.mgr->OnPresent(sc, syncInterval, flags, false, nullptr, orig, nullptr);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_Present1(IDXGISwapChain1* sc, UINT syncInterval, UINT flags, const DXGI_PRESENT_PARAMETERS* pParams) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_present1Hooks.GetOrig(Idx);
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig ? orig(sc, syncInterval, flags, pParams) : E_FAIL;
    }
    return guard.mgr->OnPresent(sc, syncInterval, flags, true, pParams, nullptr, orig);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_ResizeBuffers(IDXGISwapChain* sc, UINT bufCount, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_resizeHooks.GetOrig(Idx);
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig ? orig(sc, bufCount, w, h, fmt, flags) : E_FAIL;
    }
    return guard.mgr->OnResizeBuffers(sc, bufCount, w, h, fmt, flags, orig);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_ResizeBuffers1(
    IDXGISwapChain3* sc, UINT bufCount, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags,
    const UINT* nodeMask, IUnknown* const* ppQueues)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_resize1Hooks.GetOrig(Idx);
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig ? orig(sc, bufCount, w, h, fmt, flags, nodeMask, ppQueues) : E_FAIL;
    }
    return guard.mgr->OnResizeBuffers1(sc, bufCount, w, h, fmt, flags, nodeMask, ppQueues, orig);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_SetColorSpace1(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE cs) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_setCs1Hooks.GetOrig(Idx);
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig ? orig(sc, cs) : E_FAIL;
    }
    return guard.mgr->OnSetColorSpace1(sc, cs, orig);
}

void HandleRealSwapChainCreated(IDXGISwapChain* sc, IUnknown* pDevice) {
    if (!sc || tl_inIsolatedLateProbe) return;
    auto& obs = EarlyObserver::Instance();
    obs.TryArmLazySystemCreationHooks();
    if (pDevice) {
        ID3D12CommandQueue* q12 = nullptr;
        if (SUCCEEDED(pDevice->QueryInterface(__uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q12))) && q12) {
            obs.BindD3D12QueueVtable(q12);
            ID3D12Device* dev12 = nullptr;
            if (SUCCEEDED(q12->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dev12))) && dev12) {
                obs.BindD3D12DeviceVtable(dev12);
                dev12->Release();
            }
            q12->Release();
        }
    }
    obs.BindSwapChainVtable(sc);
    obs.NotifyFirstSwapChainObservedFromCreation();
    if (auto* mgr = obs.Manager()) {
        if (pDevice) {
            mgr->OnSwapChainCreated(sc, pDevice);
        }
    }
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_CreateSwapChain(
    IDXGIFactory* fac, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_createScHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(fac, pDevice, pDesc, ppSwapChain);
    }
    HRESULT hr = orig(fac, pDevice, pDesc, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        HandleRealSwapChainCreated(*ppSwapChain, pDevice);
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_CreateSwapChainForHwnd(
    IDXGIFactory2* fac, IUnknown* pDevice, HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFsDesc,
    IDXGIOutput* pRestrict, IDXGISwapChain1** ppSwapChain)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_createScHwndHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(fac, pDevice, hWnd, pDesc, pFsDesc, pRestrict, ppSwapChain);
    }
    HRESULT hr = orig(fac, pDevice, hWnd, pDesc, pFsDesc, pRestrict, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        HandleRealSwapChainCreated(*ppSwapChain, pDevice);
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_CreateSwapChainForCoreWindow(
    IDXGIFactory2* fac, IUnknown* pDevice, IUnknown* pWindow,
    const DXGI_SWAP_CHAIN_DESC1* pDesc, IDXGIOutput* pRestrict, IDXGISwapChain1** ppSwapChain)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_createScCoreHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(fac, pDevice, pWindow, pDesc, pRestrict, ppSwapChain);
    }
    HRESULT hr = orig(fac, pDevice, pWindow, pDesc, pRestrict, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        HandleRealSwapChainCreated(*ppSwapChain, pDevice);
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_CreateSwapChainForComposition(
    IDXGIFactory2* fac, IUnknown* pDevice, const DXGI_SWAP_CHAIN_DESC1* pDesc,
    IDXGIOutput* pRestrict, IDXGISwapChain1** ppSwapChain)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_createScCompHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(fac, pDevice, pDesc, pRestrict, ppSwapChain);
    }
    HRESULT hr = orig(fac, pDevice, pDesc, pRestrict, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        HandleRealSwapChainCreated(*ppSwapChain, pDevice);
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_CreateCommandQueue(
    ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid, void** ppQueue)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_createCmdQueueHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(dev, desc, riid, ppQueue);
    }
    HRESULT hr = orig(dev, desc, riid, ppQueue);
    if (SUCCEEDED(hr) && ppQueue && *ppQueue) {
        ID3D12CommandQueue* q12 = nullptr;
        if (SUCCEEDED(reinterpret_cast<IUnknown*>(*ppQueue)->QueryInterface(
                __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q12))) && q12)
        {
            EarlyObserver::Instance().NotifyD3d12QueueObserved();
            EarlyObserver::Instance().BindD3D12QueueVtable(q12);
            q12->Release();
        }
    }
    return hr;
}

template <size_t Idx>
void STDMETHODCALLTYPE Thunk_ExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_execCmdListsHooks.GetOrig(Idx);
    if (!orig) return;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        orig(queue, count, lists);
        return;
    }
    guard.mgr->OnExecuteCommandLists(queue, count, lists, orig);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_QueueSignal(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_queueSignalHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(queue, fence, value);
    }
    const void* callerRet = _ReturnAddress();
    return guard.mgr->OnQueueSignal(queue, fence, value, callerRet, orig);
}

// --- WASAPI pass-through observation & eRender-only deterministic ledger thunks ---

template <size_t Idx>
ULONG STDMETHODCALLTYPE Thunk_AudioClientRelease(IUnknown* unk) {
    auto orig = EarlyObserver::Instance().m_audioReleaseHooks.GetOrig(Idx);
    if (!orig) return 0;
    const bool tracked = DeterministicAudioManager::Instance().IsTrackedRenderClientFast(unk);
    const ULONG ref = orig(unk);
    if (tracked && ref == 0) {
        DeterministicAudioManager::Instance().OnRenderStreamReleasedToZero(reinterpret_cast<IAudioClient*>(unk));
    }
    return ref;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClientGetBufferSize(IAudioClient* client, UINT32* pNumBufferFrames) {
    auto orig = EarlyObserver::Instance().m_audioGetBufSizeHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!DeterministicAudioManager::Instance().IsTrackedRenderClientFast(client)) {
        return orig(client, pNumBufferFrames);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(client, pNumBufferFrames);
    }
    HRESULT hr = E_FAIL;
    if (DeterministicAudioManager::Instance().OnRenderStreamGetBufferSize(client, pNumBufferFrames, orig, hr)) {
        return hr;
    }
    return orig(client, pNumBufferFrames);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClientGetCurrentPadding(IAudioClient* client, UINT32* pPadding) {
    auto orig = EarlyObserver::Instance().m_audioGetPaddingHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!DeterministicAudioManager::Instance().IsTrackedRenderClientFast(client)) {
        return orig(client, pPadding);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(client, pPadding);
    }
    HRESULT hr = E_FAIL;
    if (DeterministicAudioManager::Instance().OnRenderStreamGetCurrentPadding(client, pPadding, orig, hr)) {
        return hr;
    }
    return orig(client, pPadding);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClientStart(IAudioClient* client) {
    auto orig = EarlyObserver::Instance().m_audioStartHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!DeterministicAudioManager::Instance().IsTrackedRenderClientFast(client)) {
        return orig(client);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(client);
    }
    HRESULT hr = E_FAIL;
    if (DeterministicAudioManager::Instance().OnRenderStreamStart(client, orig, hr)) {
        return hr;
    }
    return orig(client);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClientStop(IAudioClient* client) {
    auto orig = EarlyObserver::Instance().m_audioStopHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!DeterministicAudioManager::Instance().IsTrackedRenderClientFast(client)) {
        return orig(client);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(client);
    }
    HRESULT hr = E_FAIL;
    if (DeterministicAudioManager::Instance().OnRenderStreamStop(client, orig, hr)) {
        return hr;
    }
    return orig(client);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClientReset(IAudioClient* client) {
    auto orig = EarlyObserver::Instance().m_audioResetHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!DeterministicAudioManager::Instance().IsTrackedRenderClientFast(client)) {
        return orig(client);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(client);
    }
    HRESULT hr = E_FAIL;
    if (DeterministicAudioManager::Instance().OnRenderStreamReset(client, orig, hr)) {
        return hr;
    }
    return orig(client);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClientSetEventHandle(IAudioClient* client, HANDLE hEvent) {
    auto orig = EarlyObserver::Instance().m_audioSetEventHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!DeterministicAudioManager::Instance().IsTrackedRenderClientFast(client)) {
        return orig(client, hEvent);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(client, hEvent);
    }
    HRESULT hr = E_FAIL;
    if (DeterministicAudioManager::Instance().OnRenderStreamSetEventHandle(client, hEvent, orig, hr)) {
        return hr;
    }
    return orig(client, hEvent);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClientGetService(IAudioClient* client, REFIID riid, void** ppv) {
    auto orig = EarlyObserver::Instance().m_audioGetServiceHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (tl_inRenderClientCheck || !DeterministicAudioManager::Instance().IsTrackedRenderClientFast(client)) {
        return orig(client, riid, ppv);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(client, riid, ppv);
    }
    HRESULT hr = orig(client, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv &&
        (GuidEq(riid, kIidIAudioRenderClient) || GuidEq(riid, kIidIAudioClock)))
    {
        DeterministicAudioManager::Instance().OnRenderStreamGetService(client, riid, *ppv);
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_RenderClientGetBuffer(IAudioRenderClient* rc, UINT32 numFramesReq, BYTE** ppData) {
    auto orig = EarlyObserver::Instance().m_renderGetBufferHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!DeterministicAudioManager::Instance().IsTrackedRenderSurfaceFast(rc)) {
        return orig(rc, numFramesReq, ppData);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(rc, numFramesReq, ppData);
    }
    HRESULT hr = E_FAIL;
    if (DeterministicAudioManager::Instance().OnRenderClientGetBuffer(rc, numFramesReq, ppData, orig, hr)) {
        return hr;
    }
    return orig(rc, numFramesReq, ppData);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_RenderClientReleaseBuffer(IAudioRenderClient* rc, UINT32 numFramesWritten, DWORD dwFlags) {
    auto orig = EarlyObserver::Instance().m_renderReleaseBufHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!DeterministicAudioManager::Instance().IsTrackedRenderSurfaceFast(rc)) {
        return orig(rc, numFramesWritten, dwFlags);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(rc, numFramesWritten, dwFlags);
    }
    HRESULT hr = E_FAIL;
    if (DeterministicAudioManager::Instance().OnRenderClientReleaseBuffer(rc, numFramesWritten, dwFlags, orig, hr)) {
        return hr;
    }
    return orig(rc, numFramesWritten, dwFlags);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClockGetFrequency(IAudioClock* clk, UINT64* pu64Freq) {
    auto orig = EarlyObserver::Instance().m_clockGetFreqHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!DeterministicAudioManager::Instance().IsTrackedAudioClockFast(clk)) {
        return orig(clk, pu64Freq);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(clk, pu64Freq);
    }
    HRESULT hr = E_FAIL;
    if (DeterministicAudioManager::Instance().OnAudioClockGetFrequency(clk, pu64Freq, orig, hr)) {
        return hr;
    }
    return orig(clk, pu64Freq);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClockGetPosition(IAudioClock* clk, UINT64* pu64Pos, UINT64* pu64QpcPos) {
    auto orig = EarlyObserver::Instance().m_clockGetPosHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!DeterministicAudioManager::Instance().IsTrackedAudioClockFast(clk)) {
        return orig(clk, pu64Pos, pu64QpcPos);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(clk, pu64Pos, pu64QpcPos);
    }
    HRESULT hr = E_FAIL;
    if (DeterministicAudioManager::Instance().OnAudioClockGetPosition(clk, pu64Pos, pu64QpcPos, orig, hr)) {
        return hr;
    }
    return orig(clk, pu64Pos, pu64QpcPos);
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClientInitialize(
    IAudioClient* client, AUDCLNT_SHAREMODE shareMode, DWORD streamFlags,
    REFERENCE_TIME bufDur, REFERENCE_TIME periodicity, const WAVEFORMATEX* fmt, LPCGUID sessionGuid)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_audioInitHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(client, shareMode, streamFlags, bufDur, periodicity, fmt, sessionGuid);
    }
    HRESULT hr = orig(client, shareMode, streamFlags, bufDur, periodicity, fmt, sessionGuid);
    if (SUCCEEDED(hr) && (streamFlags & AUDCLNT_STREAMFLAGS_LOOPBACK) == 0 &&
        EarlyObserver::Instance().IsKnownOrVerifiedRenderClient(client))
    {
        EarlyObserver::Instance().RecordObservedAudioStream(
            ParseWaveFormat(fmt, streamFlags, bufDur, periodicity, false));
        void** vt = *reinterpret_cast<void***>(client);
        auto origBufSz = EarlyObserver::Instance().m_audioGetBufSizeHooks.FindOrigForTarget(vt[4]);
        DeterministicAudioManager::Instance().OnRenderStreamInitialized(
            client, shareMode, streamFlags, bufDur, periodicity, 0, fmt, false, origBufSz);
        if (auto origPad = EarlyObserver::Instance().m_audioGetPaddingHooks.FindOrigForTarget(vt[6])) {
            DeterministicAudioManager::Instance().RegisterStreamOrigPaddingFn(client, origPad);
        }
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_AudioClientInitShared(
    IAudioClient3* client, DWORD streamFlags, UINT32 periodInFrames, const WAVEFORMATEX* fmt, LPCGUID sessionGuid)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_audioInitSharedHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(client, streamFlags, periodInFrames, fmt, sessionGuid);
    }
    HRESULT hr = orig(client, streamFlags, periodInFrames, fmt, sessionGuid);
    if (SUCCEEDED(hr) && (streamFlags & AUDCLNT_STREAMFLAGS_LOOPBACK) == 0 &&
        EarlyObserver::Instance().IsKnownOrVerifiedRenderClient(client))
    {
        int64_t period100ns = 0;
        if (fmt && fmt->nSamplesPerSec > 0 && periodInFrames > 0) {
            period100ns = static_cast<int64_t>((static_cast<uint64_t>(periodInFrames) * 10000000ULL) / fmt->nSamplesPerSec);
        }
        EarlyObserver::Instance().RecordObservedAudioStream(
            ParseWaveFormat(fmt, streamFlags, period100ns, period100ns, true));
        void** vt = *reinterpret_cast<void***>(static_cast<IAudioClient*>(client));
        auto origBufSz = EarlyObserver::Instance().m_audioGetBufSizeHooks.FindOrigForTarget(vt[4]);
        DeterministicAudioManager::Instance().OnRenderStreamInitialized(
            client, AUDCLNT_SHAREMODE_SHARED, streamFlags, period100ns, period100ns, periodInFrames, fmt, true, origBufSz);
        if (auto origPad = EarlyObserver::Instance().m_audioGetPaddingHooks.FindOrigForTarget(vt[6])) {
            DeterministicAudioManager::Instance().RegisterStreamOrigPaddingFn(client, origPad);
        }
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_MMDeviceActivate(
    IMMDevice* dev, REFIID iid, DWORD clsCtx, PROPVARIANT* actParams, void** ppInterface)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_mmDeviceActivateHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(dev, iid, clsCtx, actParams, ppInterface);
    }
    HRESULT hr = orig(dev, iid, clsCtx, actParams, ppInterface);
    if (SUCCEEDED(hr) && ppInterface && *ppInterface && IsAudioClientIid(iid) && QueryDeviceIsRenderEndpoint(dev)) {
        IAudioClient* ac = nullptr;
        if (SUCCEEDED(reinterpret_cast<IUnknown*>(*ppInterface)->QueryInterface(
                kIidIAudioClient, reinterpret_cast<void**>(&ac))) && ac)
        {
            EarlyObserver::Instance().RegisterKnownRenderClient(ac);
            EarlyObserver::Instance().BindAudioClientVtable(ac);
            ac->Release();
        }
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_CollectionItem(IMMDeviceCollection* coll, UINT nDevice, IMMDevice** ppDevice) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_collectionItemHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(coll, nDevice, ppDevice);
    }
    HRESULT hr = orig(coll, nDevice, ppDevice);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice && QueryDeviceIsRenderEndpoint(*ppDevice)) {
        EarlyObserver::Instance().BindMMDeviceVtable(*ppDevice);
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_EnumAudioEndpoints(
    IMMDeviceEnumerator* en, EDataFlow dataFlow, DWORD stateMask, IMMDeviceCollection** ppDevices)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_enumEndpointsHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(en, dataFlow, stateMask, ppDevices);
    }
    HRESULT hr = orig(en, dataFlow, stateMask, ppDevices);
    if (SUCCEEDED(hr) && ppDevices && *ppDevices && (dataFlow == eRender || dataFlow == eAll)) {
        EarlyObserver::Instance().BindMMDeviceCollectionVtable(*ppDevices);
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_GetDefaultAudioEndpoint(
    IMMDeviceEnumerator* en, EDataFlow dataFlow, ERole role, IMMDevice** ppEndpoint)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_getDefaultEndpointHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(en, dataFlow, role, ppEndpoint);
    }
    HRESULT hr = orig(en, dataFlow, role, ppEndpoint);
    if (SUCCEEDED(hr) && ppEndpoint && *ppEndpoint && dataFlow == eRender) {
        EarlyObserver::Instance().BindMMDeviceVtable(*ppEndpoint);
    }
    return hr;
}

template <size_t Idx>
HRESULT STDMETHODCALLTYPE Thunk_GetDevice(IMMDeviceEnumerator* en, LPCWSTR pwstrId, IMMDevice** ppDevice) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_getDeviceHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(en, pwstrId, ppDevice);
    }
    HRESULT hr = orig(en, pwstrId, ppDevice);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice && QueryDeviceIsRenderEndpoint(*ppDevice)) {
        EarlyObserver::Instance().BindMMDeviceVtable(*ppDevice);
    }
    return hr;
}

// Per-operation single-shot COM proxy for confirmed render `ActivateAudioInterfaceAsync` requests.
// Eliminates shared C++ completion-handler vtable detouring completely: excluded (microphone/capture/loopback)
// and unrecognized requests forward the caller's raw handler untouched with ZERO UECapture code on their
// `ActivateCompleted` path!
class RenderActivationCompletionProxy final
    : public IActivateAudioInterfaceCompletionHandler
    , public IAgileObject
{
public:
    explicit RenderActivationCompletionProxy(IActivateAudioInterfaceCompletionHandler* inner)
        : m_inner(inner)
    {
        if (m_inner) {
            m_inner->AddRef();
            IUnknown* tmp = nullptr;
            if (SUCCEEDED(m_inner->QueryInterface(kIidIAgileObject, reinterpret_cast<void**>(&tmp))) && tmp) {
                tmp->Release();
                m_innerIsAgile = true;
            } else if (SUCCEEDED(m_inner->QueryInterface(kIidIMarshal, reinterpret_cast<void**>(&tmp))) && tmp) {
                tmp->Release();
                m_innerIsAgile = true;
            }
        }
    }

    ~RenderActivationCompletionProxy() {
        if (m_inner) {
            m_inner->Release();
            m_inner = nullptr;
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (GuidEq(riid, kIidIUnknown) || GuidEq(riid, __uuidof(IActivateAudioInterfaceCompletionHandler))) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        if (m_innerIsAgile && GuidEq(riid, kIidIAgileObject)) {
            *ppv = static_cast<IAgileObject*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_acq_rel) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
        if (!m_consumed.exchange(true, std::memory_order_acq_rel) && op) {
            ScopedObserverCall guard;
            if (guard.mgr && !guard.mgr->IsHooksBypassed() && !tl_inIsolatedLateProbe) {
                HRESULT actHr = E_FAIL;
                IUnknown* unk = nullptr;
                if (SUCCEEDED(op->GetActivateResult(&actHr, &unk)) && SUCCEEDED(actHr) && unk) {
                    IAudioClient* ac = nullptr;
                    if (SUCCEEDED(unk->QueryInterface(kIidIAudioClient, reinterpret_cast<void**>(&ac))) && ac) {
                        EarlyObserver::Instance().BindAudioClientVtable(ac);
                        ac->Release();
                    }
                    unk->Release();
                }
            }
        }
        return m_inner ? m_inner->ActivateCompleted(op) : S_OK;
    }

private:
    std::atomic<LONG>                         m_refCount{ 1 };
    std::atomic<bool>                         m_consumed{ false };
    IActivateAudioInterfaceCompletionHandler* m_inner        = nullptr;
    bool                                      m_innerIsAgile = false;
};

// --- Top-level OS Creation Entrypoint Hooks (each backed by 4-slot append-only MultiDetourGroup!) ---

template <size_t Idx>
HMODULE WINAPI Thunk_LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    auto orig = EarlyObserver::Instance().m_loadLibraryExWHooks.GetOrig(Idx);
    if (!orig) return nullptr;

    const bool isDataLoad = (dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) != 0;

    const int depth = ++tl_loadLibraryDepth;
    HMODULE hMod = orig(lpLibFileName, hFile, dwFlags);
    --tl_loadLibraryDepth;

    if (!hMod || isDataLoad || depth > 1 || tl_inIsolatedLateProbe ||
        EarlyObserver::Instance().m_allLazyHooksArmed.load(std::memory_order_acquire))
    {
        return hMod;
    }

    // Check ACTUAL loaded system modules (handles extensionless names like L"d3d12" AND transitive DLL dependencies!)
    if (EarlyObserver::Instance().HasUnarmedLoadedSystemModule()) {
        ScopedObserverCall guard;
        if (guard.mgr && !guard.mgr->IsHooksBypassed()) {
            ++tl_loadLibraryDepth;
            EarlyObserver::Instance().TryArmLazySystemCreationHooks();
            --tl_loadLibraryDepth;
        }
    }
    return hMod;
}

template <size_t Idx>
HRESULT WINAPI Thunk_CreateDXGIFactory(REFIID riid, void** ppFactory) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_createFacHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(riid, ppFactory);
    }
    HRESULT hr = orig(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        EarlyObserver::Instance().TryArmLazySystemCreationHooks();
        EarlyObserver::Instance().BindFactoryVtable(reinterpret_cast<IUnknown*>(*ppFactory));
    }
    return hr;
}

template <size_t Idx>
HRESULT WINAPI Thunk_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_createFac1Hooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(riid, ppFactory);
    }
    HRESULT hr = orig(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        EarlyObserver::Instance().TryArmLazySystemCreationHooks();
        EarlyObserver::Instance().BindFactoryVtable(reinterpret_cast<IUnknown*>(*ppFactory));
    }
    return hr;
}

template <size_t Idx>
HRESULT WINAPI Thunk_CreateDXGIFactory2(UINT flags, REFIID riid, void** ppFactory) {
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_createFac2Hooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(flags, riid, ppFactory);
    }
    HRESULT hr = orig(flags, riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
        EarlyObserver::Instance().TryArmLazySystemCreationHooks();
        EarlyObserver::Instance().BindFactoryVtable(reinterpret_cast<IUnknown*>(*ppFactory));
    }
    return hr;
}

template <size_t Idx>
HRESULT WINAPI Thunk_D3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL minFl, REFIID riid, void** ppDevice) {
    if constexpr (Idx == 0) {
        EarlyObserver::Instance().WaitTestD3d12Slot0HoldIfArmed();
    }
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_d3d12CreateHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(pAdapter, minFl, riid, ppDevice);
    }
    HRESULT hr = orig(pAdapter, minFl, riid, ppDevice);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) {
        ID3D12Device* dev12 = nullptr;
        if (SUCCEEDED(reinterpret_cast<IUnknown*>(*ppDevice)->QueryInterface(
                __uuidof(ID3D12Device), reinterpret_cast<void**>(&dev12))) && dev12)
        {
            EarlyObserver::Instance().NotifyD3d12DeviceObserved();
            EarlyObserver::Instance().BindD3D12DeviceVtable(dev12);
            dev12->Release();
        }
    }
    return hr;
}

template <size_t Idx>
HRESULT WINAPI Thunk_D3D11CreateDevice(
    IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE driverType, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL* pFls, UINT flCount, UINT sdkVer,
    ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pOutFl, ID3D11DeviceContext** ppCtx)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_d3d11CreateHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(pAdapter, driverType, sw, flags, pFls, flCount, sdkVer, ppDevice, pOutFl, ppCtx);
    }
    HRESULT hr = orig(pAdapter, driverType, sw, flags, pFls, flCount, sdkVer, ppDevice, pOutFl, ppCtx);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) {
        EarlyObserver::Instance().NotifyD3d11DeviceObserved();
    }
    return hr;
}

template <size_t Idx>
HRESULT WINAPI Thunk_D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE driverType, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL* pFls, UINT flCount, UINT sdkVer,
    const DXGI_SWAP_CHAIN_DESC* pScDesc, IDXGISwapChain** ppSwapChain,
    ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pOutFl, ID3D11DeviceContext** ppCtx)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_d3d11CreateAndScHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(pAdapter, driverType, sw, flags, pFls, flCount, sdkVer, pScDesc, ppSwapChain, ppDevice, pOutFl, ppCtx);
    }
    HRESULT hr = orig(pAdapter, driverType, sw, flags, pFls, flCount, sdkVer, pScDesc, ppSwapChain, ppDevice, pOutFl, ppCtx);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) {
        EarlyObserver::Instance().NotifyD3d11DeviceObserved();
    }
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        IUnknown* devUnk = (ppDevice && *ppDevice) ? static_cast<IUnknown*>(*ppDevice) : nullptr;
        HandleRealSwapChainCreated(*ppSwapChain, devUnk);
    }
    return hr;
}

template <size_t Idx>
HRESULT WINAPI Thunk_CoCreateInstance(REFCLSID rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsContext, REFIID riid, LPVOID* ppv) {
    auto orig = EarlyObserver::Instance().m_coCreateHooks.GetOrig(Idx);
    if (!orig) return E_FAIL;
    if (!GuidEq(rclsid, kClsidMMDeviceEnumerator)) {
        return orig(rclsid, pUnkOuter, dwClsContext, riid, ppv);
    }
    ScopedObserverCall guard;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return orig(rclsid, pUnkOuter, dwClsContext, riid, ppv);
    }
    HRESULT hr = orig(rclsid, pUnkOuter, dwClsContext, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv) {
        EarlyObserver::Instance().TryArmLazySystemCreationHooks();
        IMMDeviceEnumerator* en = nullptr;
        if (SUCCEEDED(reinterpret_cast<IUnknown*>(*ppv)->QueryInterface(
                kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&en))) && en)
        {
            EarlyObserver::Instance().BindMMDeviceEnumeratorVtable(en);
            en->Release();
        }
    }
    return hr;
}

template <size_t Idx>
HRESULT WINAPI Thunk_ActivateAudioInterfaceAsync(
    LPCWSTR deviceInterfacePath, REFIID riid, PROPVARIANT* activationParams,
    IActivateAudioInterfaceCompletionHandler* completionHandler,
    IActivateAudioInterfaceAsyncOperation** activationOperation)
{
    ScopedObserverCall guard;
    auto orig = EarlyObserver::Instance().m_activateAudioAsyncHooks.GetOrig(Idx);
    auto testBackend = reinterpret_cast<EarlyObserver::PFN_ActivateAudioAsync>(
        EarlyObserver::Instance().GetTestActivateAudioAsyncBackendRaw());
    auto invokeTarget = testBackend ? testBackend : orig;
    if (!invokeTarget) return E_FAIL;
    if (!guard.mgr || guard.mgr->IsHooksBypassed() || tl_inIsolatedLateProbe) {
        guard.Leave();
        return invokeTarget(deviceInterfacePath, riid, activationParams, completionHandler, activationOperation);
    }
    if (IsExcludedAudioInterfacePath(deviceInterfacePath)) {
        EarlyObserver::Instance().NotifyExcludedAudioAsyncObserved();
        if (EarlyObserver::Instance().ShouldShortCircuitExcludedAudioAsyncForTest()) {
            guard.Leave();
            return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        }
        guard.Leave();
        return invokeTarget(deviceInterfacePath, riid, activationParams, completionHandler, activationOperation);
    }
    if (completionHandler && activationOperation && IsAudioClientIid(riid) &&
        IsObservableRenderAudioInterfacePath(deviceInterfacePath))
    {
        auto* proxy = new (std::nothrow) RenderActivationCompletionProxy(completionHandler);
        if (proxy) {
            guard.Leave();
            HRESULT hr = invokeTarget(
                deviceInterfacePath,
                riid,
                activationParams,
                static_cast<IActivateAudioInterfaceCompletionHandler*>(proxy),
                activationOperation);
            proxy->Release();
            return hr;
        }
    }
    // Excluded, non-IAudioClient, or unrecognized/unknown interface path: forward raw completionHandler
    // untouched with ZERO proxy wrapping and ZERO handler vtable detour!
    guard.Leave();
    return invokeTarget(deviceInterfacePath, riid, activationParams, completionHandler, activationOperation);
}

#define UECAP_THUNK_ARRAY_4(fn) { \
    reinterpret_cast<void*>(&fn<0>), \
    reinterpret_cast<void*>(&fn<1>), \
    reinterpret_cast<void*>(&fn<2>), \
    reinterpret_cast<void*>(&fn<3>)  \
}

#define UECAP_THUNK_ARRAY_8(fn) { \
    reinterpret_cast<void*>(&fn<0>), \
    reinterpret_cast<void*>(&fn<1>), \
    reinterpret_cast<void*>(&fn<2>), \
    reinterpret_cast<void*>(&fn<3>), \
    reinterpret_cast<void*>(&fn<4>), \
    reinterpret_cast<void*>(&fn<5>), \
    reinterpret_cast<void*>(&fn<6>), \
    reinterpret_cast<void*>(&fn<7>)  \
}

DWORD WINAPI IsolatedLateFallbackThreadProc(LPVOID param) {
    std::unique_ptr<std::shared_ptr<LateFallbackProbeState>> holder(
        static_cast<std::shared_ptr<LateFallbackProbeState>*>(param));
    std::shared_ptr<LateFallbackProbeState> state = *holder;
    holder.reset();

    tl_inIsolatedLateProbe  = true;
    tl_activeLateProbeState = state.get();
    auto finish = [&](bool ok, const std::string& diagStr, bool wasCancelled) {
        if (wasCancelled && state->obs) {
            state->obs->IncrementCancelledProbeCount();
        } else if (ok && state->obs) {
            state->obs->RecordProbeCompletedGeneration(state->generation);
        }
        {
            std::lock_guard lock(state->resultMu);
            state->ok   = ok;
            state->diag = diagStr;
        }
        state->finished.store(true, std::memory_order_release);
        if (state->doneEvt) SetEvent(state->doneEvt);
        tl_activeLateProbeState = nullptr;
        tl_inIsolatedLateProbe  = false;
    };

    if (state->testDelayMs > 0) {
        // Deliberately simulate an uninterruptible driver/OS call inside the isolated probe thread.
        Sleep(state->testDelayMs);
    }
    if (state->cancelled.load(std::memory_order_acquire)) {
        finish(false, "cancelled_before_probe", true);
        return 0;
    }

    auto isAborted = [&]() -> bool {
        return state->cancelled.load(std::memory_order_acquire) ||
               !state->mgr ||
               state->mgr->IsHooksBypassed() ||
               state->obs->Manager() != state->mgr ||
               state->generation != state->obs->GetProbeGeneration();
    };

    std::ostringstream diag;
    HMODULE hDxgi  = hook::LoadSystem32Module(L"dxgi.dll");
    HMODULE hD3d11 = hook::LoadSystem32Module(L"d3d11.dll");
    HMODULE hD3d12 = hook::LoadSystem32Module(L"d3d12.dll");
    if (!hDxgi) {
        finish(false, "Failed to load System32\\dxgi.dll", false);
        return 0;
    }
    if (isAborted()) {
        finish(false, "cancelled_after_module_load", true);
        return 0;
    }

    using PFN_CreateFac1 = HRESULT(WINAPI*)(REFIID, void**);
    auto fnCreateFac1 = reinterpret_cast<PFN_CreateFac1>(GetProcAddress(hDxgi, "CreateDXGIFactory1"));
    if (!fnCreateFac1) {
        finish(false, "CreateDXGIFactory1 missing in dxgi.dll", false);
        return 0;
    }

    WNDCLASSEXW wc{ sizeof(WNDCLASSEXW) };
    wc.lpfnWndProc   = DefWindowProcW;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"UECapLateProbeWndCls";
    RegisterClassExW(&wc);
    HWND dummyHwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);

    IDXGIFactory2* fac2 = nullptr;
    fnCreateFac1(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&fac2));
    if (fac2 && !isAborted()) {
        state->obs->BindFactoryVtable(fac2);
    }

    if (hD3d11 && fac2 && dummyHwnd && !isAborted()) {
        auto fnD3D11Create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(hD3d11, "D3D11CreateDevice"));
        if (fnD3D11Create) {
            ID3D11Device*        dev11 = nullptr;
            ID3D11DeviceContext* ctx11 = nullptr;
            D3D_FEATURE_LEVEL    fl{};
            if (SUCCEEDED(fnD3D11Create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev11, &fl, &ctx11)) ||
                SUCCEEDED(fnD3D11Create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev11, &fl, &ctx11)))
            {
                if (!isAborted()) {
                    DXGI_SWAP_CHAIN_DESC1 sd{};
                    sd.Width       = 16;
                    sd.Height      = 16;
                    sd.Format      = DXGI_FORMAT_B8G8R8A8_UNORM;
                    sd.SampleDesc  = { 1, 0 };
                    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                    sd.BufferCount = 2;
                    sd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;

                    IDXGISwapChain1* sc1 = nullptr;
                    if (SUCCEEDED(fac2->CreateSwapChainForHwnd(dev11, dummyHwnd, &sd, nullptr, nullptr, &sc1)) && sc1) {
                        if (!isAborted()) {
                            state->obs->BindSwapChainVtable(sc1);
                        }
                        sc1->Release();
                    }
                }
                if (ctx11) ctx11->Release();
                if (dev11) dev11->Release();
            }
        }
    }

    if (hD3d12 && !isAborted()) {
        auto fnD3D12Create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(hD3d12, "D3D12CreateDevice"));
        if (fnD3D12Create) {
            ID3D12Device* dev12 = nullptr;
            if (SUCCEEDED(fnD3D12Create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&dev12))) && dev12) {
                if (!isAborted()) {
                    state->obs->BindD3D12DeviceVtable(dev12);
                    D3D12_COMMAND_QUEUE_DESC qd{};
                    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                    ID3D12CommandQueue* q12 = nullptr;
                    if (!isAborted() &&
                        SUCCEEDED(dev12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&q12))) && q12)
                    {
                        if (!isAborted()) {
                            state->obs->BindD3D12QueueVtable(q12);
                        }
                        q12->Release();
                    }
                }
                dev12->Release();
            }
        }
    }

    if (fac2) fac2->Release();
    if (dummyHwnd) DestroyWindow(dummyHwnd);

    if (isAborted()) {
        finish(false, "cancelled_during_probe", true);
        return 0;
    }

    diag << "LateProbe(Present=" << (state->obs->HasSwapChainHooks() ? "ok" : "fail")
         << " QueueSignal=" << (state->obs->HasQueueSignalHooks() ? "ok" : "none") << ")";
    finish(state->obs->HasSwapChainHooks(), diag.str(), false);
    return 0;
}

} // namespace

EarlyObserver& EarlyObserver::Instance() {
    static EarlyObserver s_inst;
    return s_inst;
}

void EarlyObserver::UpdateDxgiModuleRange(HMODULE hDxgi) {
    if (!hDxgi) return;
    auto* mgr = m_mgr.load(std::memory_order_acquire);
    if (!mgr) return;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hDxgi);
    if (dos && dos->e_magic == IMAGE_DOS_SIGNATURE) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
            reinterpret_cast<const uint8_t*>(hDxgi) + dos->e_lfanew);
        if (nt && nt->Signature == IMAGE_NT_SIGNATURE) {
            const uintptr_t base = reinterpret_cast<uintptr_t>(hDxgi);
            mgr->SetDxgiModuleRange(base, base + nt->OptionalHeader.SizeOfImage);
        }
    }
}

bool EarlyObserver::CanCommitGraphicsBindLocked() const {
    if ((m_globalPublishGate.load(std::memory_order_seq_cst) & kPublishSealedBit) != 0u) return false;
    auto* mgr = m_mgr.load(std::memory_order_seq_cst);
    if (!mgr || mgr->IsHooksBypassed()) return false;
    if (tl_inIsolatedLateProbe) {
        if (!tl_activeLateProbeState) return false;
        if ((tl_activeLateProbeState->publishGate.load(std::memory_order_seq_cst) & kPublishSealedBit) != 0u) return false;
        if (tl_activeLateProbeState->cancelled.load(std::memory_order_seq_cst)) return false;
        if (tl_activeLateProbeState->generation != m_probeGeneration.load(std::memory_order_seq_cst)) return false;
    }
    return true;
}

bool EarlyObserver::TryEnterGraphicsBindCommit() {
    std::lock_guard lock(m_bindCommitMu);
    if (!CanCommitGraphicsBindLocked()) return false;
    ++m_activeBindCommits;
    return true;
}

void EarlyObserver::LeaveGraphicsBindCommit() {
    bool notify = false;
    {
        std::lock_guard lock(m_bindCommitMu);
        if (m_activeBindCommits > 0) {
            --m_activeBindCommits;
            notify = (m_activeBindCommits == 0);
        }
    }
    if (notify) m_bindCommitCv.notify_all();
}

bool EarlyObserver::TryEnterGraphicsPublishGate() {
    if (!TryEnterAtomicPublishGate(m_globalPublishGate)) {
        return false;
    }
    auto* mgr = m_mgr.load(std::memory_order_seq_cst);
    if (!mgr || mgr->IsHooksBypassed()) {
        LeaveAtomicPublishGate(m_globalPublishGate);
        return false;
    }
    if (tl_inIsolatedLateProbe) {
        if (!tl_activeLateProbeState ||
            !TryEnterAtomicPublishGate(tl_activeLateProbeState->publishGate))
        {
            LeaveAtomicPublishGate(m_globalPublishGate);
            return false;
        }
        if (tl_activeLateProbeState->cancelled.load(std::memory_order_seq_cst) ||
            tl_activeLateProbeState->generation != m_probeGeneration.load(std::memory_order_seq_cst))
        {
            LeaveAtomicPublishGate(tl_activeLateProbeState->publishGate);
            LeaveAtomicPublishGate(m_globalPublishGate);
            return false;
        }
    }
    return true;
}

void EarlyObserver::LeaveGraphicsPublishGate() {
    if (tl_inIsolatedLateProbe && tl_activeLateProbeState) {
        LeaveAtomicPublishGate(tl_activeLateProbeState->publishGate);
    }
    LeaveAtomicPublishGate(m_globalPublishGate);
}

bool EarlyObserver::StaticTryEnterGraphicsPublishGate(void* ctx) {
    return ctx ? static_cast<EarlyObserver*>(ctx)->TryEnterGraphicsPublishGate() : false;
}

void EarlyObserver::StaticLeaveGraphicsPublishGate(void* ctx) {
    if (ctx) static_cast<EarlyObserver*>(ctx)->LeaveGraphicsPublishGate();
}

void EarlyObserver::SetTestLateProbeBarriers(HANDLE preRegReached, HANDLE preRegHold, HANDLE inBindComReached, HANDLE inBindComHold) {
    m_testPreRegisterReachedEvt.store(preRegReached, std::memory_order_release);
    m_testPreRegisterHoldEvt.store(preRegHold, std::memory_order_release);
    m_testInBindComReachedEvt.store(inBindComReached, std::memory_order_release);
    m_testInBindComHoldEvt.store(inBindComHold, std::memory_order_release);
}

void EarlyObserver::SetTestD3d12Slot0HoldBarriers(HANDLE enteredEvt, HANDLE holdEvt) {
    m_testD3d12Slot0EnteredEvt.store(enteredEvt, std::memory_order_release);
    m_testD3d12Slot0HoldEvt.store(holdEvt, std::memory_order_release);
}

void EarlyObserver::WaitTestD3d12Slot0HoldIfArmed() const {
    HANDLE hHold = m_testD3d12Slot0HoldEvt.load(std::memory_order_acquire);
    if (!hHold) return;
    if (HANDLE hEntered = m_testD3d12Slot0EnteredEvt.load(std::memory_order_acquire)) {
        SetEvent(hEntered);
    }
    WaitForSingleObject(hHold, 5000);
}

bool EarlyObserver::QueryD3d12CreateSlotTestInfo(
    uint32_t& outCount,
    bool&     outSlot0Retired,
    bool&     outSlot1Installed,
    void*&    outOrig0,
    void*&    outOrig1) const
{
    outCount          = m_d3d12CreateHooks.count.load(std::memory_order_acquire);
    outSlot0Retired   = m_d3d12CreateHooks.slots[0].slotRetired.load(std::memory_order_acquire);
    outSlot1Installed = m_d3d12CreateHooks.slots[1].installed.load(std::memory_order_acquire);
    outOrig0          = m_d3d12CreateHooks.origFns[0].load(std::memory_order_acquire);
    outOrig1          = m_d3d12CreateHooks.origFns[1].load(std::memory_order_acquire);
    return true;
}

HRESULT EarlyObserver::InvokeD3d12CreateSlot0ForTest(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** ppDevice) {
    return Thunk_D3D12CreateDevice<0>(adapter, fl, riid, ppDevice);
}

template <typename FnSig, size_t kCap>
bool EarlyObserver::TryArmExportGroupLocked(
    HMODULE                              hMod,
    const char*                          symName,
    hook::MultiDetourGroup<FnSig, kCap>& group,
    void* const (&thunks)[kCap],
    std::atomic<uint8_t>&                stateAtom)
{
    const auto cur = static_cast<LazyExportArmState>(stateAtom.load(std::memory_order_acquire));
    if (cur != LazyExportArmState::Unarmed) {
        return cur == LazyExportArmState::Armed;
    }
    if (group.HasAnyInstalled()) {
        stateAtom.store(static_cast<uint8_t>(LazyExportArmState::Armed), std::memory_order_release);
        return true;
    }
    FARPROC proc = GetProcAddress(hMod, symName);
    if (!proc) {
        stateAtom.store(static_cast<uint8_t>(LazyExportArmState::Unsupported), std::memory_order_release);
        return false;
    }
    char err[256]{};
    hook::DetourFailureReason failReason = hook::DetourFailureReason::None;
    if (group.InstallUnique(reinterpret_cast<void*>(proc), thunks, nullptr, err, sizeof(err), &failReason)) {
        stateAtom.store(static_cast<uint8_t>(LazyExportArmState::Armed), std::memory_order_release);
        return true;
    }
    if (failReason == hook::DetourFailureReason::PermanentUnsupported) {
        stateAtom.store(static_cast<uint8_t>(LazyExportArmState::Unsupported), std::memory_order_release);
    }
    // Transient failure (including clean CommitRelocations rollback that retired slot `i` while leaving `i+1` free):
    // strictly leave `stateAtom == Unarmed` so subsequent `LoadLibraryExW` / creation hooks retry in a fresh slot!
    return false;
}

void EarlyObserver::RecomputeAllLazyHooksArmedLocked() {
    auto settled = [](const std::atomic<uint8_t>& st) -> bool {
        return static_cast<LazyExportArmState>(st.load(std::memory_order_acquire)) != LazyExportArmState::Unarmed;
    };
    const bool allSettled =
        settled(m_stateCreateFac) &&
        settled(m_stateCreateFac1) &&
        settled(m_stateCreateFac2) &&
        settled(m_stateD3d12Create) &&
        settled(m_stateD3d11Create) &&
        settled(m_stateD3d11CreateAndSc) &&
        settled(m_stateCoCreate) &&
        settled(m_stateActivateAudioAsync);
    m_allLazyHooksArmed.store(allSettled, std::memory_order_release);
}

bool EarlyObserver::ArmCreationObservers(CaptureManager* mgr, std::string& outDiag) {
    {
        std::lock_guard lock(m_probeMu);
        m_mgr.store(mgr, std::memory_order_seq_cst);
        m_globalPublishGate.fetch_and(~kPublishSealedBit, std::memory_order_seq_cst);
        m_acceptingLateProbes = true;
    }
    hook::PinModuleForProcessLifetime(reinterpret_cast<const void*>(&Thunk_CreateDXGIFactory1<0>));

    // Load System32\dxgi.dll BEFORE acquiring `m_armLock` or hooking `LoadLibraryExW` (zero lock recursion!).
    HMODULE hDxgi = hook::LoadSystem32Module(L"dxgi.dll");

    std::ostringstream diag;
    ++tl_loadLibraryDepth;
    AcquireSRWLockExclusive(&m_armLock);

    // 1. Hook CreateDXGIFactory* entrypoints in System32\dxgi.dll (zero device, zero HWND, zero COM!).
    if (hDxgi) {
        UpdateDxgiModuleRange(hDxgi);
        void* const thFac[4]  = UECAP_THUNK_ARRAY_4(Thunk_CreateDXGIFactory);
        void* const thFac1[4] = UECAP_THUNK_ARRAY_4(Thunk_CreateDXGIFactory1);
        void* const thFac2[4] = UECAP_THUNK_ARRAY_4(Thunk_CreateDXGIFactory2);
        if (TryArmExportGroupLocked(hDxgi, "CreateDXGIFactory", m_createFacHooks, thFac, m_stateCreateFac)) {
            diag << "CreateDXGIFactory=ok ";
        }
        if (TryArmExportGroupLocked(hDxgi, "CreateDXGIFactory1", m_createFac1Hooks, thFac1, m_stateCreateFac1)) {
            diag << "CreateDXGIFactory1=ok ";
        }
        if (TryArmExportGroupLocked(hDxgi, "CreateDXGIFactory2", m_createFac2Hooks, thFac2, m_stateCreateFac2)) {
            diag << "CreateDXGIFactory2=ok ";
        }
    } else {
        diag << "dxgi=missing ";
    }

    // 2. Hook CoCreateInstance ONLY if combase.dll / ole32.dll is already loaded (zero CoInitializeEx on host thread!)
    HMODULE hCom = hook::GetLoadedSystem32OrProcessModule(L"combase.dll");
    if (!hCom) hCom = hook::GetLoadedSystem32OrProcessModule(L"ole32.dll");
    if (hCom) {
        void* const thCo[4] = UECAP_THUNK_ARRAY_4(Thunk_CoCreateInstance);
        if (TryArmExportGroupLocked(hCom, "CoCreateInstance", m_coCreateHooks, thCo, m_stateCoCreate)) {
            diag << "CoCreateInstance=ok ";
        }
    }

    // 3. Hook KernelBase.dll!LoadLibraryExW LAST so lazy-loaded d3d12/d3d11/combase/mmdevapi are caught immediately
    //    AFTER LoadLibraryExW releases the OS loader lock!
    if (!m_loadLibraryExWHooks.HasAnyInstalled()) {
        HMODULE hKb = hook::GetLoadedSystem32OrProcessModule(L"KernelBase.dll");
        if (!hKb) hKb = hook::GetLoadedSystem32OrProcessModule(L"kernel32.dll");
        if (hKb) {
            if (auto pLoadEx = GetProcAddress(hKb, "LoadLibraryExW")) {
                void* const thLoad[4] = UECAP_THUNK_ARRAY_4(Thunk_LoadLibraryExW);
                char err[256]{};
                if (m_loadLibraryExWHooks.InstallUnique(reinterpret_cast<void*>(pLoadEx), thLoad, nullptr, err, sizeof(err))) {
                    diag << "LoadLibraryExW=ok ";
                }
            }
        }
    }

    RecomputeAllLazyHooksArmedLocked();
    ReleaseSRWLockExclusive(&m_armLock);
    --tl_loadLibraryDepth;

    // Opportunistically hook already-loaded d3d12.dll / d3d11.dll / mmdevapi.dll creation exports without calling them.
    TryArmLazySystemCreationHooks();

    const bool anyFactory = m_createFacHooks.HasAnyInstalled() ||
                            m_createFac1Hooks.HasAnyInstalled() ||
                            m_createFac2Hooks.HasAnyInstalled();
    m_creationArmed.store(anyFactory, std::memory_order_release);
    outDiag = diag.str();
    return anyFactory;
}

bool EarlyObserver::HasUnarmedLoadedSystemModule() const {
    auto unarmed = [](const std::atomic<uint8_t>& st) -> bool {
        return static_cast<LazyExportArmState>(st.load(std::memory_order_acquire)) == LazyExportArmState::Unarmed;
    };
    if ((unarmed(m_stateCreateFac) || unarmed(m_stateCreateFac1) || unarmed(m_stateCreateFac2)) &&
        hook::GetLoadedSystem32OrProcessModule(L"dxgi.dll") != nullptr)
    {
        return true;
    }
    if (unarmed(m_stateD3d12Create) &&
        hook::GetLoadedSystem32OrProcessModule(L"d3d12.dll") != nullptr)
    {
        return true;
    }
    if ((unarmed(m_stateD3d11Create) || unarmed(m_stateD3d11CreateAndSc)) &&
        hook::GetLoadedSystem32OrProcessModule(L"d3d11.dll") != nullptr)
    {
        return true;
    }
    if (unarmed(m_stateCoCreate) &&
        (hook::GetLoadedSystem32OrProcessModule(L"combase.dll") != nullptr ||
         hook::GetLoadedSystem32OrProcessModule(L"ole32.dll") != nullptr))
    {
        return true;
    }
    if (unarmed(m_stateActivateAudioAsync) &&
        hook::GetLoadedSystem32OrProcessModule(L"mmdevapi.dll") != nullptr)
    {
        return true;
    }
    return false;
}

void EarlyObserver::TryArmLazySystemCreationHooks() {
    ++tl_loadLibraryDepth;
    AcquireSRWLockExclusive(&m_armLock);

    auto unarmed = [](const std::atomic<uint8_t>& st) -> bool {
        return static_cast<LazyExportArmState>(st.load(std::memory_order_acquire)) == LazyExportArmState::Unarmed;
    };

    if (unarmed(m_stateCreateFac) || unarmed(m_stateCreateFac1) || unarmed(m_stateCreateFac2)) {
        if (HMODULE hDxgi = hook::GetLoadedSystem32OrProcessModule(L"dxgi.dll")) {
            UpdateDxgiModuleRange(hDxgi);
            void* const thFac[4]  = UECAP_THUNK_ARRAY_4(Thunk_CreateDXGIFactory);
            void* const thFac1[4] = UECAP_THUNK_ARRAY_4(Thunk_CreateDXGIFactory1);
            void* const thFac2[4] = UECAP_THUNK_ARRAY_4(Thunk_CreateDXGIFactory2);
            TryArmExportGroupLocked(hDxgi, "CreateDXGIFactory",  m_createFacHooks,  thFac,  m_stateCreateFac);
            TryArmExportGroupLocked(hDxgi, "CreateDXGIFactory1", m_createFac1Hooks, thFac1, m_stateCreateFac1);
            TryArmExportGroupLocked(hDxgi, "CreateDXGIFactory2", m_createFac2Hooks, thFac2, m_stateCreateFac2);
        }
    }
    if (unarmed(m_stateD3d12Create)) {
        if (HMODULE hD3d12 = hook::GetLoadedSystem32OrProcessModule(L"d3d12.dll")) {
            void* const thD12[4] = UECAP_THUNK_ARRAY_4(Thunk_D3D12CreateDevice);
            TryArmExportGroupLocked(hD3d12, "D3D12CreateDevice", m_d3d12CreateHooks, thD12, m_stateD3d12Create);
        }
    }
    if (unarmed(m_stateD3d11Create) || unarmed(m_stateD3d11CreateAndSc)) {
        if (HMODULE hD3d11 = hook::GetLoadedSystem32OrProcessModule(L"d3d11.dll")) {
            void* const thD11[4]   = UECAP_THUNK_ARRAY_4(Thunk_D3D11CreateDevice);
            void* const thD11Sc[4] = UECAP_THUNK_ARRAY_4(Thunk_D3D11CreateDeviceAndSwapChain);
            TryArmExportGroupLocked(hD3d11, "D3D11CreateDevice",             m_d3d11CreateHooks,      thD11,   m_stateD3d11Create);
            TryArmExportGroupLocked(hD3d11, "D3D11CreateDeviceAndSwapChain", m_d3d11CreateAndScHooks, thD11Sc, m_stateD3d11CreateAndSc);
        }
    }
    if (unarmed(m_stateCoCreate)) {
        HMODULE hCom = hook::GetLoadedSystem32OrProcessModule(L"combase.dll");
        if (!hCom) hCom = hook::GetLoadedSystem32OrProcessModule(L"ole32.dll");
        if (hCom) {
            void* const thCo[4] = UECAP_THUNK_ARRAY_4(Thunk_CoCreateInstance);
            TryArmExportGroupLocked(hCom, "CoCreateInstance", m_coCreateHooks, thCo, m_stateCoCreate);
        }
    }
    if (unarmed(m_stateActivateAudioAsync)) {
        if (HMODULE hMmdev = hook::GetLoadedSystem32OrProcessModule(L"mmdevapi.dll")) {
            void* const thAct[4] = UECAP_THUNK_ARRAY_4(Thunk_ActivateAudioInterfaceAsync);
            TryArmExportGroupLocked(hMmdev, "ActivateAudioInterfaceAsync", m_activateAudioAsyncHooks, thAct, m_stateActivateAudioAsync);
        }
    }

    RecomputeAllLazyHooksArmedLocked();
    ReleaseSRWLockExclusive(&m_armLock);
    --tl_loadLibraryDepth;
}

bool EarlyObserver::IsLateProbeActive() const {
    std::lock_guard lock(m_probeMu);
    return m_activeLateProbe && !m_activeLateProbe->finished.load(std::memory_order_acquire);
}

void EarlyObserver::EnableLateProbes(CaptureManager* mgr) {
    std::lock_guard lock(m_probeMu);
    m_mgr.store(mgr, std::memory_order_seq_cst);
    m_globalPublishGate.fetch_and(~kPublishSealedBit, std::memory_order_seq_cst);
    m_acceptingLateProbes = true;
}

void EarlyObserver::RequestCancelActiveLateProbe() {
    // Strictly hold ONLY lightweight `m_probeMu` (NEVER wait on COM or `InstallUnique`!) to immediately
    // seal new probe registrations, advance `m_probeGeneration`, and signal `cancelEvt`.
    // Then seal the active probe's lock-free `publishGate` so cancellation is strictly mutually exclusive
    // with actual detour patch publication!
    std::shared_ptr<LateFallbackProbeState> active;
    {
        std::lock_guard lock(m_probeMu);
        m_acceptingLateProbes = false;
        m_probeGeneration.fetch_add(1, std::memory_order_seq_cst);
        active = m_activeLateProbe;
        if (active) {
            active->cancelled.store(true, std::memory_order_seq_cst);
            if (active->cancelEvt) {
                SetEvent(active->cancelEvt);
            }
        }
    }
    if (active) {
        SealAndDrainAtomicPublishGate(active->publishGate);
    }
}

bool EarlyObserver::CancelAndDrainLateProbe(uint32_t waitMs) {
    RequestCancelActiveLateProbe();
    std::shared_ptr<LateFallbackProbeState> pending;
    {
        std::lock_guard lock(m_probeMu);
        pending = m_activeLateProbe;
    }
    if (!pending) return true;
    if (!pending->finished.load(std::memory_order_acquire) && pending->doneEvt) {
        WaitForSingleObject(pending->doneEvt, waitMs);
    }
    if (pending->finished.load(std::memory_order_acquire)) {
        std::lock_guard lock(m_probeMu);
        if (m_activeLateProbe == pending) {
            m_activeLateProbe.reset();
        }
        return true;
    }
    return false;
}

bool EarlyObserver::RunIsolatedLateAttachFallback(
    CaptureManager* mgr,
    bool            markAsUnprovenLate,
    std::string&    outDiag,
    uint32_t        timeoutMs)
{
    hook::PinModuleForProcessLifetime(reinterpret_cast<const void*>(&Thunk_CreateDXGIFactory1<0>));

    if (HMODULE hDxgi = hook::LoadSystem32Module(L"dxgi.dll")) {
        UpdateDxgiModuleRange(hDxgi);
    }

    // Optional deterministic test barrier right BEFORE acquiring `m_probeMu` to register `m_activeLateProbe`!
    if (HANDLE hPreHold = m_testPreRegisterHoldEvt.load(std::memory_order_acquire)) {
        if (HANDLE hPreReached = m_testPreRegisterReachedEvt.load(std::memory_order_acquire)) {
            SetEvent(hPreReached);
        }
        WaitForSingleObject(hPreHold, 5000);
    }

    std::shared_ptr<LateFallbackProbeState> state;
    {
        std::lock_guard lock(m_probeMu);
        if (!m_acceptingLateProbes || !mgr || mgr->IsHooksBypassed()) {
            outDiag = "late_attach_probe_cancelled";
            return false;
        }
        m_mgr.store(mgr, std::memory_order_seq_cst);
        if (m_activeLateProbe) {
            if (!m_activeLateProbe->finished.load(std::memory_order_acquire)) {
                outDiag = "late_attach_probe_previous_still_draining";
                return false;
            }
            m_activeLateProbe.reset();
        }
        state              = std::make_shared<LateFallbackProbeState>();
        state->obs         = this;
        state->mgr         = mgr;
        state->generation  = m_probeGeneration.fetch_add(1, std::memory_order_seq_cst) + 1;
        state->testDelayMs = m_testLateProbeDelayMs.load(std::memory_order_acquire);
        state->doneEvt     = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        state->cancelEvt   = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!state->doneEvt || !state->cancelEvt) {
            outDiag = "late_attach_probe_event_alloc_failed";
            return false;
        }
        m_activeLateProbe = state;
    }

    auto* threadParam = new std::shared_ptr<LateFallbackProbeState>(state);
    HANDLE hThread = CreateThread(nullptr, 0, IsolatedLateFallbackThreadProc, threadParam, 0, nullptr);
    if (!hThread) {
        delete threadParam;
        {
            std::lock_guard lock(m_probeMu);
            if (m_activeLateProbe == state) m_activeLateProbe.reset();
        }
        outDiag = "Failed to spawn isolated late-attach probe thread";
        return false;
    }

    HANDLE waits[2] = { hThread, state->cancelEvt };
    const DWORD waitRc = WaitForMultipleObjects(2, waits, FALSE, timeoutMs);
    CloseHandle(hThread);

    if (waitRc != WAIT_OBJECT_0) {
        // Timeout or explicit shutdown cancellation: cancel worker immediately, seal its lock-free publish gate,
        // and retain `m_activeLateProbe` so NO next-generation probe can interleave until `state->finished`!
        state->cancelled.store(true, std::memory_order_seq_cst);
        if (state->cancelEvt) SetEvent(state->cancelEvt);
        SealAndDrainAtomicPublishGate(state->publishGate);
        outDiag = (waitRc == WAIT_OBJECT_0 + 1) ? "late_attach_probe_cancelled" : "late_attach_probe_timeout";
        return false;
    }

    bool ok = false;
    {
        std::lock_guard rlock(state->resultMu);
        ok      = state->ok;
        outDiag = state->diag;
    }
    {
        std::lock_guard lock(m_probeMu);
        if (m_activeLateProbe == state) {
            m_activeLateProbe.reset();
        }
    }

    if (ok && !m_firstSwapChainObserved.load(std::memory_order_acquire)) {
        m_gfxMode.store(GraphicsObserverMode::LateAttachFallback, std::memory_order_release);
    }
    if (markAsUnprovenLate) {
        MarkAudioUnprovenLateIfUnseen();
    }
    return ok;
}

void EarlyObserver::BindFactoryVtable(IUnknown* factoryObj) {
    if (!factoryObj) return;
    // Perform ALL COM QueryInterface / vtable extraction / Release COMPLETELY OUTSIDE `m_bindCommitLock`!
    void* fnCreateSc     = nullptr;
    void* fnCreateScHwnd = nullptr;
    void* fnCreateScCore = nullptr;
    void* fnCreateScComp = nullptr;

    IDXGIFactory* fac1 = nullptr;
    if (SUCCEEDED(factoryObj->QueryInterface(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&fac1))) && fac1) {
        void** vt = *reinterpret_cast<void***>(fac1);
        fnCreateSc = vt[10];
        fac1->Release();
    }
    IDXGIFactory2* fac2 = nullptr;
    if (SUCCEEDED(factoryObj->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&fac2))) && fac2) {
        void** vt2 = *reinterpret_cast<void***>(fac2);
        fnCreateScHwnd = vt2[15];
        if (vt2[16] != vt2[15]) fnCreateScCore = vt2[16];
        if (vt2[24] != vt2[15] && vt2[24] != vt2[16]) fnCreateScComp = vt2[24];
        fac2->Release();
    }

    ScopedGraphicsBindCommit commit(*this);
    if (!commit.entered) return;
    const hook::DetourPublishGate pubGate{
        &EarlyObserver::StaticTryEnterGraphicsPublishGate,
        &EarlyObserver::StaticLeaveGraphicsPublishGate,
        this
    };
    if (fnCreateSc) {
        void* const thunksSc[8] = UECAP_THUNK_ARRAY_8(Thunk_CreateSwapChain);
        m_createScHooks.InstallUnique(fnCreateSc, thunksSc, nullptr, nullptr, 0, nullptr, &pubGate);
    }
    if (fnCreateScHwnd) {
        void* const thunksHwnd[8] = UECAP_THUNK_ARRAY_8(Thunk_CreateSwapChainForHwnd);
        m_createScHwndHooks.InstallUnique(fnCreateScHwnd, thunksHwnd, nullptr, nullptr, 0, nullptr, &pubGate);
    }
    if (fnCreateScCore) {
        void* const thunksCore[8] = UECAP_THUNK_ARRAY_8(Thunk_CreateSwapChainForCoreWindow);
        m_createScCoreHooks.InstallUnique(fnCreateScCore, thunksCore, nullptr, nullptr, 0, nullptr, &pubGate);
    }
    if (fnCreateScComp) {
        void* const thunksComp[8] = UECAP_THUNK_ARRAY_8(Thunk_CreateSwapChainForComposition);
        m_createScCompHooks.InstallUnique(fnCreateScComp, thunksComp, nullptr, nullptr, 0, nullptr, &pubGate);
    }
}

void EarlyObserver::BindD3D12DeviceVtable(ID3D12Device* dev) {
    if (!dev) return;
    void** vt = *reinterpret_cast<void***>(dev);
    void* fnCreateCmdQ = vt[8];

    ScopedGraphicsBindCommit commit(*this);
    if (!commit.entered || !fnCreateCmdQ) return;
    const hook::DetourPublishGate pubGate{
        &EarlyObserver::StaticTryEnterGraphicsPublishGate,
        &EarlyObserver::StaticLeaveGraphicsPublishGate,
        this
    };
    void* const thunks[8] = UECAP_THUNK_ARRAY_8(Thunk_CreateCommandQueue);
    m_createCmdQueueHooks.InstallUnique(fnCreateCmdQ, thunks, nullptr, nullptr, 0, nullptr, &pubGate);
}

void EarlyObserver::BindD3D12QueueVtable(ID3D12CommandQueue* queue) {
    if (!queue) return;
    void** vt = *reinterpret_cast<void***>(queue);
    void* fnExec = vt[10];
    void* fnSig  = (vt[14] != vt[10]) ? vt[14] : nullptr;

    ScopedGraphicsBindCommit commit(*this);
    if (!commit.entered) return;
    const hook::DetourPublishGate pubGate{
        &EarlyObserver::StaticTryEnterGraphicsPublishGate,
        &EarlyObserver::StaticLeaveGraphicsPublishGate,
        this
    };
    if (fnExec) {
        void* const thunksExec[8] = UECAP_THUNK_ARRAY_8(Thunk_ExecuteCommandLists);
        m_execCmdListsHooks.InstallUnique(fnExec, thunksExec, nullptr, nullptr, 0, nullptr, &pubGate);
    }
    if (fnSig) {
        void* const thunksSig[8] = UECAP_THUNK_ARRAY_8(Thunk_QueueSignal);
        if (m_queueSignalHooks.InstallUnique(fnSig, thunksSig, nullptr, nullptr, 0, nullptr, &pubGate)) {
            if (auto* mgr = m_mgr.load(std::memory_order_acquire)) {
                mgr->SetQueueSignalHookActive(true);
            }
        }
    }
}

void EarlyObserver::BindSwapChainVtable(IDXGISwapChain* sc) {
    if (!sc) return;
    // Perform ALL COM QueryInterface / vtable extraction / Release COMPLETELY OUTSIDE commit tracking!
    void** vt = *reinterpret_cast<void***>(sc);
    void* fnPresent     = vt[8];
    void* fnResize      = vt[13];
    void* fnPresent1    = nullptr;
    void* fnSetCs1      = nullptr;
    void* fnResize1     = nullptr;

    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1))) && sc1) {
        void** vt1 = *reinterpret_cast<void***>(sc1);
        if (vt1[22] != fnPresent) fnPresent1 = vt1[22];
        sc1->Release();
    }
    IDXGISwapChain3* sc3 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&sc3))) && sc3) {
        void** vt3 = *reinterpret_cast<void***>(sc3);
        fnSetCs1 = vt3[38];
        if (vt3[39] != fnResize) fnResize1 = vt3[39];
        sc3->Release();
    }

    // Optional deterministic test barrier simulating a slow/blocked COM step inside late-probe BindSwapChainVtable
    // (proves `RequestCancelActiveLateProbe()` wakes worker without waiting on COM, and stale commit is rejected!).
    if (tl_inIsolatedLateProbe) {
        if (HANDLE hHold = m_testInBindComHoldEvt.load(std::memory_order_acquire)) {
            if (HANDLE hReached = m_testInBindComReachedEvt.load(std::memory_order_acquire)) {
                SetEvent(hReached);
            }
            WaitForSingleObject(hHold, 5000);
        }
    }

    ScopedGraphicsBindCommit commit(*this);
    if (!commit.entered) return;

    const hook::DetourPublishGate pubGate{
        &EarlyObserver::StaticTryEnterGraphicsPublishGate,
        &EarlyObserver::StaticLeaveGraphicsPublishGate,
        this
    };
    if (fnPresent) {
        void* const thunksPresent[8] = UECAP_THUNK_ARRAY_8(Thunk_Present);
        m_presentHooks.InstallUnique(fnPresent, thunksPresent, nullptr, nullptr, 0, nullptr, &pubGate);
    }
    if (fnResize) {
        void* const thunksResize[8] = UECAP_THUNK_ARRAY_8(Thunk_ResizeBuffers);
        m_resizeHooks.InstallUnique(fnResize, thunksResize, nullptr, nullptr, 0, nullptr, &pubGate);
    }
    if (fnPresent1) {
        void* const thunksPresent1[8] = UECAP_THUNK_ARRAY_8(Thunk_Present1);
        m_present1Hooks.InstallUnique(fnPresent1, thunksPresent1, nullptr, nullptr, 0, nullptr, &pubGate);
    }
    if (fnSetCs1) {
        void* const thunksCs1[8] = UECAP_THUNK_ARRAY_8(Thunk_SetColorSpace1);
        m_setCs1Hooks.InstallUnique(fnSetCs1, thunksCs1, nullptr, nullptr, 0, nullptr, &pubGate);
    }
    if (fnResize1) {
        void* const thunksResize1[8] = UECAP_THUNK_ARRAY_8(Thunk_ResizeBuffers1);
        m_resize1Hooks.InstallUnique(fnResize1, thunksResize1, nullptr, nullptr, 0, nullptr, &pubGate);
    }
}

void EarlyObserver::BindMMDeviceEnumeratorVtable(IMMDeviceEnumerator* enumerator) {
    if (!enumerator) return;
    void** vt = *reinterpret_cast<void***>(enumerator);
    void* const thunksEnum[8] = UECAP_THUNK_ARRAY_8(Thunk_EnumAudioEndpoints);
    void* const thunksDef[8]  = UECAP_THUNK_ARRAY_8(Thunk_GetDefaultAudioEndpoint);
    void* const thunksDev[8]  = UECAP_THUNK_ARRAY_8(Thunk_GetDevice);
    m_enumEndpointsHooks.InstallUnique(vt[3], thunksEnum);
    m_getDefaultEndpointHooks.InstallUnique(vt[4], thunksDef);
    m_getDeviceHooks.InstallUnique(vt[5], thunksDev);
}

void EarlyObserver::BindMMDeviceCollectionVtable(IMMDeviceCollection* coll) {
    if (!coll) return;
    void** vt = *reinterpret_cast<void***>(coll);
    void* const thunksItem[8] = UECAP_THUNK_ARRAY_8(Thunk_CollectionItem);
    m_collectionItemHooks.InstallUnique(vt[4], thunksItem);
}

void EarlyObserver::BindMMDeviceVtable(IMMDevice* device) {
    if (!device) return;
    void** vt = *reinterpret_cast<void***>(device);
    void* const thunksAct[8] = UECAP_THUNK_ARRAY_8(Thunk_MMDeviceActivate);
    m_mmDeviceActivateHooks.InstallUnique(vt[3], thunksAct);
}

void EarlyObserver::BindAudioClientVtable(IAudioClient* client) {
    if (!client) return;
    void** vt = *reinterpret_cast<void***>(client);
    // IAudioClient vtable slots (audioclient.h):
    //   2=Release, 3=Initialize, 4=GetBufferSize, 6=GetCurrentPadding,
    //   10=Start, 11=Stop, 12=Reset, 13=SetEventHandle, 14=GetService
    void* const thunksInit[8]       = UECAP_THUNK_ARRAY_8(Thunk_AudioClientInitialize);
    void* const thunksRel[8]        = UECAP_THUNK_ARRAY_8(Thunk_AudioClientRelease);
    void* const thunksBufSz[8]      = UECAP_THUNK_ARRAY_8(Thunk_AudioClientGetBufferSize);
    void* const thunksPad[8]        = UECAP_THUNK_ARRAY_8(Thunk_AudioClientGetCurrentPadding);
    void* const thunksStart[8]      = UECAP_THUNK_ARRAY_8(Thunk_AudioClientStart);
    void* const thunksStop[8]       = UECAP_THUNK_ARRAY_8(Thunk_AudioClientStop);
    void* const thunksReset[8]      = UECAP_THUNK_ARRAY_8(Thunk_AudioClientReset);
    void* const thunksSetEvt[8]     = UECAP_THUNK_ARRAY_8(Thunk_AudioClientSetEventHandle);
    void* const thunksGetSvc[8]     = UECAP_THUNK_ARRAY_8(Thunk_AudioClientGetService);

    m_audioInitHooks.InstallUnique(vt[3], thunksInit);
    if (vt[2])  m_audioReleaseHooks.InstallUnique(vt[2], thunksRel);
    if (vt[4])  m_audioGetBufSizeHooks.InstallUnique(vt[4], thunksBufSz);
    if (vt[6])  m_audioGetPaddingHooks.InstallUnique(vt[6], thunksPad);
    if (vt[10]) m_audioStartHooks.InstallUnique(vt[10], thunksStart);
    if (vt[11]) m_audioStopHooks.InstallUnique(vt[11], thunksStop);
    if (vt[12]) m_audioResetHooks.InstallUnique(vt[12], thunksReset);
    if (vt[13]) m_audioSetEventHooks.InstallUnique(vt[13], thunksSetEvt);
    if (vt[14]) m_audioGetServiceHooks.InstallUnique(vt[14], thunksGetSvc);

    IAudioClient3* ac3 = nullptr;
    if (SUCCEEDED(client->QueryInterface(kIidIAudioClient3, reinterpret_cast<void**>(&ac3))) && ac3) {
        void** vt3 = *reinterpret_cast<void***>(ac3);
        void* const thunksInitShared[8] = UECAP_THUNK_ARRAY_8(Thunk_AudioClientInitShared);
        m_audioInitSharedHooks.InstallUnique(vt3[20], thunksInitShared);
        ac3->Release();
    }
}

void EarlyObserver::BindAudioRenderClientVtable(IAudioRenderClient* renderClient) {
    if (!renderClient) return;
    void** vt = *reinterpret_cast<void***>(renderClient);
    // IAudioRenderClient vtable slots: 3=GetBuffer, 4=ReleaseBuffer
    void* const thunksGet[8] = UECAP_THUNK_ARRAY_8(Thunk_RenderClientGetBuffer);
    void* const thunksRel[8] = UECAP_THUNK_ARRAY_8(Thunk_RenderClientReleaseBuffer);
    if (vt[3]) m_renderGetBufferHooks.InstallUnique(vt[3], thunksGet);
    if (vt[4]) m_renderReleaseBufHooks.InstallUnique(vt[4], thunksRel);
    DeterministicAudioManager::Instance().RegisterStreamOrigRenderFns(
        renderClient,
        m_renderGetBufferHooks.FindOrigForTarget(vt[3]),
        m_renderReleaseBufHooks.FindOrigForTarget(vt[4]));
}

void EarlyObserver::BindAudioClockVtable(IAudioClock* audioClock) {
    if (!audioClock) return;
    void** vt = *reinterpret_cast<void***>(audioClock);
    // IAudioClock vtable slots: 3=GetFrequency, 4=GetPosition
    void* const thunksFreq[8] = UECAP_THUNK_ARRAY_8(Thunk_AudioClockGetFrequency);
    void* const thunksPos[8]  = UECAP_THUNK_ARRAY_8(Thunk_AudioClockGetPosition);
    if (vt[3]) m_clockGetFreqHooks.InstallUnique(vt[3], thunksFreq);
    if (vt[4]) m_clockGetPosHooks.InstallUnique(vt[4], thunksPos);
}

void EarlyObserver::RegisterKnownRenderClient(IAudioClient* client) {
    if (!client) return;
    AcquireSRWLockExclusive(&m_audioLogLock);
    if (std::find(m_knownRenderClients.begin(), m_knownRenderClients.end(), client) == m_knownRenderClients.end()) {
        if (m_knownRenderClients.size() >= 64) {
            m_knownRenderClients.erase(m_knownRenderClients.begin());
        }
        m_knownRenderClients.push_back(client);
    }
    ReleaseSRWLockExclusive(&m_audioLogLock);
}

bool EarlyObserver::IsKnownOrVerifiedRenderClient(IAudioClient* client) const {
    if (!client) return false;
    // Authoritative WASAPI protocol check: only initialized eRender clients support `IID_IAudioRenderClient`!
    // Capture/microphone clients always return `AUDCLNT_E_WRONG_ENDPOINT_TYPE`.
    // Guarded with `tl_inRenderClientCheck` so our probe never registers temporary render surfaces in the ledger.
    tl_inRenderClientCheck = true;
    IUnknown* renderSvc = nullptr;
    const HRESULT hr = client->GetService(kIidIAudioRenderClient, reinterpret_cast<void**>(&renderSvc));
    tl_inRenderClientCheck = false;
    if (SUCCEEDED(hr) && renderSvc) {
        renderSvc->Release();
        return true;
    }
    return false;
}

void EarlyObserver::NotifyFirstSwapChainObservedFromCreation() {
    m_firstSwapChainObserved.store(true, std::memory_order_release);
    m_gfxMode.store(GraphicsObserverMode::EarlyCreationObserved, std::memory_order_release);
}

void EarlyObserver::RecordObservedAudioStream(const ObservedAudioStreamInfo& info) {
    AcquireSRWLockExclusive(&m_audioLogLock);
    if (m_observedAudioStreams.size() >= 64) {
        m_observedAudioStreams.erase(m_observedAudioStreams.begin());
    }
    m_observedAudioStreams.push_back(info);
    ReleaseSRWLockExclusive(&m_audioLogLock);

    if (!info.isLoopback) {
        m_observedRenderAudioStreams.fetch_add(1, std::memory_order_acq_rel);
        m_audMode.store(AudioObserverMode::EarlyWasapiObserved, std::memory_order_release);
    }
}

void EarlyObserver::MarkAudioUnprovenLateIfUnseen() {
    AudioObserverMode expected = AudioObserverMode::ArmedWaiting;
    m_audMode.compare_exchange_strong(expected, AudioObserverMode::UnprovenLateAttach, std::memory_order_acq_rel);
}

const char* EarlyObserver::GetGraphicsObserverModeName() const {
    switch (m_gfxMode.load(std::memory_order_acquire)) {
        case GraphicsObserverMode::ArmedWaiting:          return "observer_armed_waiting";
        case GraphicsObserverMode::EarlyCreationObserved: return "early_creation_observed";
        case GraphicsObserverMode::LateAttachFallback:    return "late_attach_vtable_probe";
    }
    return "observer_armed_waiting";
}

const char* EarlyObserver::GetAudioObserverModeName() const {
    switch (m_audMode.load(std::memory_order_acquire)) {
        case AudioObserverMode::ArmedWaiting:        return "observer_armed_waiting";
        case AudioObserverMode::EarlyWasapiObserved: return "early_wasapi_observed";
        case AudioObserverMode::UnprovenLateAttach:  return "unproven_late_attach";
    }
    return "observer_armed_waiting";
}

std::vector<ObservedAudioStreamInfo> EarlyObserver::GetObservedAudioStreamsSnapshot() const {
    AcquireSRWLockShared(&m_audioLogLock);
    auto copy = m_observedAudioStreams;
    ReleaseSRWLockShared(&m_audioLogLock);
    return copy;
}

bool EarlyObserver::ShutdownAndBypass(uint32_t drainTimeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(drainTimeoutMs);
    RequestCancelActiveLateProbe();
    if (auto* mgr = m_mgr.exchange(nullptr, std::memory_order_seq_cst)) {
        mgr->SetQueueSignalHookActive(false);
    }
    // Lock-free atomic fence mutually exclusive with microsecond-scale `InstallDetour` patch publication!
    SealAndDrainAtomicPublishGate(m_globalPublishGate);

    auto remainingMs = [&]() -> uint32_t {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return 0u;
        return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    };

    const bool probeDrained = CancelAndDrainLateProbe(remainingMs());
    bool commitsDrained = false;
    {
        std::unique_lock lock(m_bindCommitMu);
        commitsDrained = m_bindCommitCv.wait_until(lock, deadline, [this]() {
            return m_activeBindCommits == 0;
        });
    }
    // Keep all installed append-only MultiDetourGroup & OS creation detours resident in pass-through mode
    // (module is process-lifetime pinned via PinModuleForProcessLifetime): zero slot-reuse or overlay-chain hazards!
    AcquireSRWLockExclusive(&m_audioLogLock);
    m_knownRenderClients.clear();
    ReleaseSRWLockExclusive(&m_audioLogLock);
    return probeDrained && commitsDrained;
}

} // namespace uecap
