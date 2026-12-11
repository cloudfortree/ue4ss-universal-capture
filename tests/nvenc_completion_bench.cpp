#include "nvenc_d3d12_zerocopy.h"
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>

using Microsoft::WRL::ComPtr;
using namespace uecap;

bool RunNvencCompletionBench(const std::wstring& file, bool asynchronous) {
    constexpr UINT width = 640, height = 360, frames = 12;
    constexpr UINT maxSlots = NvEncD3D12ZeroCopy::kMaxZeroCopySlots;
    ComPtr<ID3D11Device> base;
    ComPtr<ID3D11DeviceContext> baseContext;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &base, nullptr, &baseContext))) return false;
    ComPtr<ID3D11Device5> device;
    ComPtr<ID3D11DeviceContext4> context;
    if (FAILED(base.As(&device)) || FAILED(baseContext.As(&context))) return false;
    auto caps = ProbeD3D11GpuCapabilities(base.Get(), nullptr);
    // Select the SDK's synchronous contract on the same physical encoder.
    if (!asynchronous) caps.hevcCaps.supportsAsync = false;
    const auto budget = EvaluateSessionVramBudget(caps, width, height, 4, width, height, true, false, true, false);
    if (!budget.canFitZeroCopy) return false;
    const UINT slots = std::clamp(budget.ringSlots, 3u, maxSlots);
    ComPtr<ID3D11Fence> inputFence, releaseFence;
    if (FAILED(device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&inputFence))) ||
        FAILED(device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&releaseFence)))) return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    std::array<ComPtr<ID3D11Texture2D>, maxSlots> textures;
    std::array<ComPtr<ID3D11RenderTargetView>, maxSlots> views;
    std::array<ID3D11Texture2D*, maxSlots> pointers{};
    for (UINT i = 0; i < slots; ++i) {
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &textures[i])) ||
            FAILED(device->CreateRenderTargetView(textures[i].Get(), nullptr, &views[i]))) return false;
        pointers[i] = textures[i].Get();
    }
    std::array<std::atomic<uint64_t>, maxSlots> returned{};
    std::atomic<bool> quarantined{false};
    NvEncD3D12ZeroCopy encoder;
    NvZeroCopyConfig cfg{};
    cfg.codec = "hevc";
    cfg.qualityMode = "master_uhq";
    cfg.allowUhqLookahead = budget.allowUhqLookahead;
    cfg.inputFormat = desc.Format;
    cfg.outputPath = file;
    cfg.width = width;
    cfg.height = height;
    cfg.fps = 60;
    std::string info, error;
    auto release = [&](UINT slot, uint64_t value, bool failed) {
        if (failed) quarantined.store(true);
        returned[slot].store(value);
    };
    if (!encoder.StartD3D11(device.Get(), caps, cfg, L"", pointers.data(), slots, inputFence.Get(),
                            releaseFence.Get(), release, info, error)) {
        std::printf("  NVENC initialization failed: %s\n", error.c_str());
        return false;
    }
    const size_t depth = encoder.LookaheadDepth();
    bool ok = encoder.UsesAsyncEvents() == (asynchronous && caps.hevcCaps.supportsAsync);
    if (!asynchronous) ok &= depth == 0;
    for (UINT i = 0; i < frames && ok; ++i) {
        const UINT slot = i % slots;
        if (i >= slots) {
            const ULONGLONG deadline = GetTickCount64() + 4000;
            while (returned[slot].load() < i - slots + 1 && !quarantined.load() && GetTickCount64() < deadline) Sleep(1);
            if (returned[slot].load() < i - slots + 1 || FAILED(context->Wait(releaseFence.Get(), i - slots + 1))) {
                ok = false;
                break;
            }
        }
        const float t = float(i) / frames;
        const float color[]{.1f+.85f*t, .35f, .9f*(1.f-t), 1.f};
        context->ClearRenderTargetView(views[slot].Get(), color);
        if (FAILED(context->Signal(inputFence.Get(), i + 1))) { ok = false; break; }
        context->Flush();
        bool accepted = false;
        ok = encoder.EncodeVramSlot(slot, i+1, i+1, 17+i, int64_t(i)*1000000/60, accepted, error) && accepted;
        if (i == 0 && depth) Sleep(4200);
    }
    const bool stopped = encoder.Stop();
    std::printf("  NVENC %s lookahead=%zu input_pause_ms=%d packets=%llu clean=%d %s\n",
        asynchronous ? "async" : "sync", depth, depth ? 4200 : 0, encoder.GetMuxedPackets(), stopped, error.c_str());
    return ok && stopped && !quarantined.load() && encoder.GetMuxedPackets() == frames;
}
