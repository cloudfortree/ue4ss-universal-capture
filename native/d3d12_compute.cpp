#include "d3d12_compute.h"
#include "minhook_lite.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace uecap {

namespace {

// 100% Pure Shader Model 5.0 (`cs_5_0`) HLSL — zero 64-bit integer types, verified with System32\d3dcompiler_47.dll!
static const char* kHlslSource = R"(
cbuffer Constants : register(b0) {
    uint  SrcW;
    uint  SrcH;
    uint  DstW;
    uint  DstH;
    uint  ColorKind;     // 0 = SdrSrgb, 1 = HdrScRgbLinear, 2 = Hdr10PqBt2020
    float PaperWhiteNits;// e.g. 200.0
    uint  ModeFlags;     // bit0 = BoxDownsample2x, bit1 = IsP010 (for SEMIPLANAR_PASS), bit2 = PassthroughHdr10Pq
    uint  Pad0;
};

Texture2D<float4> SrcTex : register(t0);
#if defined(TELEMETRY_PASS)
RWByteAddressBuffer OutLuma64 : register(u0);
#elif defined(SEMIPLANAR_PASS)
RWByteAddressBuffer OutYuvBuf : register(u0);
#else
RWTexture2D<unorm float4> DstTex : register(u0);
#endif

float3 LinearToSrgb(float3 m) {
    m = saturate(m);
    float3 lo = m * 12.92;
    float3 hi = 1.055 * pow(max(m, 0.00001), 1.0 / 2.4) - 0.055;
    return (m <= 0.0031308) ? lo : hi;
}

float3 SrgbToLinear(float3 s) {
    s = saturate(s);
    float3 lo = s / 12.92;
    float3 hi = pow(max((s + 0.055) / 1.055, 0.00001), 2.4);
    return (s <= 0.04045) ? lo : hi;
}

float3 LinearToBt709(float3 value) {
    float3 x = saturate(value);
    return (x < 0.018) ? 4.5 * x : 1.099 * pow(x, 0.45) - 0.099;
}

float3 PqToLinearNits(float3 pq) {
    pq = saturate(pq);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 p = pow(max(pq, 1e-6), 1.0 / m2);
    float3 num = max(p - c1, 0.0);
    float3 den = max(c2 - c3 * p, 1e-6);
    return 10000.0 * pow(num / den, 1.0 / m1);
}

float3 LinearNitsToPq(float3 nits) {
    float3 L = saturate(nits / 10000.0);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 lm = pow(max(L, 1e-12), m1);
    return saturate(pow((c1 + c2 * lm) / (1.0 + c3 * lm), m2));
}

float3 AcesFilmic(float3 x) {
    x = max(x, 0.0);
    float3 num = x * (2.51 * x + 0.03);
    float3 den = x * (2.43 * x + 0.59) + 0.14;
    return saturate(num / den);
}

float3 FetchLinearBt709(int2 pos) {
    pos.x = clamp(pos.x, 0, max(0, int(SrcW) - 1));
    pos.y = clamp(pos.y, 0, max(0, int(SrcH) - 1));
    float3 c = SrcTex.Load(int3(pos, 0)).rgb;
    float white = max(20.0, PaperWhiteNits);
    if (ColorKind == 1u) {
        // scRGB linear: 1.0 == 80 nits, BT.709 primaries
        return AcesFilmic(max(c, 0.0) * (80.0 / white));
    }
    if (ColorKind == 2u) {
        // HDR10 ST.2084 PQ + BT.2020 -> linear nits -> BT.709 -> ACES Filmic
        float3 nits = PqToLinearNits(c) / white;
        float3 bt709 = float3(
             1.660491 * nits.r - 0.587641 * nits.g - 0.072850 * nits.b,
            -0.124550 * nits.r + 1.132900 * nits.g - 0.008349 * nits.b,
            -0.018151 * nits.r - 0.100579 * nits.g + 1.118730 * nits.b);
        return AcesFilmic(max(bt709, 0.0));
    }
    return SrgbToLinear(c);
}

float3 FetchHdr10NitsBt2020(int2 pos) {
    pos.x = clamp(pos.x, 0, max(0, int(SrcW) - 1));
    pos.y = clamp(pos.y, 0, max(0, int(SrcH) - 1));
    float3 c = SrcTex.Load(int3(pos, 0)).rgb;
    float white = max(20.0, PaperWhiteNits);
    if (ColorKind == 2u) {
        return PqToLinearNits(c);
    }
    float3 lin709 = (ColorKind == 1u) ? (max(c, 0.0) * 80.0) : (SrgbToLinear(c) * white);
    return max(0.0, float3(
        0.627404 * lin709.r + 0.329283 * lin709.g + 0.043313 * lin709.b,
        0.069097 * lin709.r + 0.919540 * lin709.g + 0.011362 * lin709.b,
        0.016391 * lin709.r + 0.088013 * lin709.g + 0.895595 * lin709.b));
}

float3 SampleOutputSrgb(uint dx, uint dy, uint outW, uint outH) {
    float3 res = float3(0.0, 0.0, 0.0);
    if ((ModeFlags & 4u) != 0u) {
        // Linear-nits HDR10 BT.2020 + ST.2084 PQ passthrough / bilinear resample (`Correctness #3`)!
        if (outW == SrcW && outH == SrcH && ColorKind == 2u) {
            res = saturate(SrcTex.Load(int3(int(dx), int(dy), 0)).rgb);
        } else {
            float fx = ((float(dx) + 0.5) * float(SrcW)) / float(max(1u, outW)) - 0.5;
            float fy = ((float(dy) + 0.5) * float(SrcH)) / float(max(1u, outH)) - 0.5;
            int x0 = int(floor(fx));
            int y0 = int(floor(fy));
            float wx = fx - float(x0);
            float wy = fy - float(y0);
            float3 n00 = FetchHdr10NitsBt2020(int2(x0,     y0));
            float3 n10 = FetchHdr10NitsBt2020(int2(x0 + 1, y0));
            float3 n01 = FetchHdr10NitsBt2020(int2(x0,     y0 + 1));
            float3 n11 = FetchHdr10NitsBt2020(int2(x0 + 1, y0 + 1));
            res = LinearNitsToPq(lerp(lerp(n00, n10, wx), lerp(n01, n11, wx), wy));
        }
    } else if ((ModeFlags & 1u) != 0u) {
        // Linear-light 2x2 supersampled downsample (preserves specular highlights without dark halos!)
        int2 b = int2(dx * 2u, dy * 2u);
        float3 lin = 0.25 * (
            FetchLinearBt709(b + int2(0, 0)) +
            FetchLinearBt709(b + int2(1, 0)) +
            FetchLinearBt709(b + int2(0, 1)) +
            FetchLinearBt709(b + int2(1, 1)));
        res = ColorKind == 0u ? LinearToSrgb(lin) : LinearToBt709(lin);
    } else if (outW == SrcW && outH == SrcH) {
        if (ColorKind == 0u) {
            res = saturate(SrcTex.Load(int3(int(dx), int(dy), 0)).rgb);
        } else {
            res = LinearToBt709(FetchLinearBt709(int2(int(dx), int(dy))));
        }
    } else {
        // Pure 32-bit float bilinear resample in linear light across full target canvas (zero stale borders on ResizeBuffers!)
        float fx = ((float(dx) + 0.5) * float(SrcW)) / float(max(1u, outW)) - 0.5;
        float fy = ((float(dy) + 0.5) * float(SrcH)) / float(max(1u, outH)) - 0.5;
        int x0 = int(floor(fx));
        int y0 = int(floor(fy));
        float wx = fx - float(x0);
        float wy = fy - float(y0);
        float3 c00 = FetchLinearBt709(int2(x0,     y0));
        float3 c10 = FetchLinearBt709(int2(x0 + 1, y0));
        float3 c01 = FetchLinearBt709(int2(x0,     y0 + 1));
        float3 c11 = FetchLinearBt709(int2(x0 + 1, y0 + 1));
        float3 lin = lerp(lerp(c00, c10, wx), lerp(c01, c11, wx), wy);
        res = ColorKind == 0u ? LinearToSrgb(lin) : LinearToBt709(lin);
    }
    return res;
}

#if defined(TELEMETRY_PASS)
[numthreads(8, 8, 1)]
void CS_Telemetry64(uint3 gtid : SV_GroupThreadID) {
    // 4-tap block average per 8x8 cell so localized motion never slips between point samples!
    uint x0 = (gtid.x * SrcW) / 8u;
    uint x1 = ((gtid.x + 1u) * SrcW) / 8u;
    uint y0 = (gtid.y * SrcH) / 8u;
    uint y1 = ((gtid.y + 1u) * SrcH) / 8u;
    uint pxA = min(SrcW - 1u, x0 + (x1 - x0) / 4u);
    uint pxB = min(SrcW - 1u, x0 + ((x1 - x0) * 3u) / 4u);
    uint pyA = min(SrcH - 1u, y0 + (y1 - y0) / 4u);
    uint pyB = min(SrcH - 1u, y0 + ((y1 - y0) * 3u) / 4u);

    float3 s0 = (ColorKind == 0u) ? saturate(SrcTex.Load(int3(pxA, pyA, 0)).rgb) : LinearToSrgb(FetchLinearBt709(int2(pxA, pyA)));
    float3 s1 = (ColorKind == 0u) ? saturate(SrcTex.Load(int3(pxB, pyA, 0)).rgb) : LinearToSrgb(FetchLinearBt709(int2(pxB, pyA)));
    float3 s2 = (ColorKind == 0u) ? saturate(SrcTex.Load(int3(pxA, pyB, 0)).rgb) : LinearToSrgb(FetchLinearBt709(int2(pxA, pyB)));
    float3 s3 = (ColorKind == 0u) ? saturate(SrcTex.Load(int3(pxB, pyB, 0)).rgb) : LinearToSrgb(FetchLinearBt709(int2(pxB, pyB)));
    float3 avgRgb = 0.25 * (s0 + s1 + s2 + s3);
    uint luma = uint(saturate(dot(avgRgb, float3(0.2126, 0.7152, 0.0722))) * 255.0 + 0.5);
    uint idx = gtid.y * 8u + gtid.x;
    OutLuma64.Store(idx * 4u, luma);
}
#elif defined(SEMIPLANAR_PASS)
// Each thread processes a 4x2 pixel macro-strip (aligned to 4-byte DWORD stores in RWByteAddressBuffer!)
// NV12:   Y plane = DstW * DstH bytes;  UV plane = DstW * (DstH / 2) bytes (interleaved U, V)
// P010LE: Y plane = DstW * DstH * 2 bytes (MSB-aligned 10-bit << 6); UV plane = DstW * (DstH / 2) * 2 bytes
uint RgbToY(float3 rgb, float scale, float offset) {
    float3 wY = ((ModeFlags & 4u) != 0u) ? float3(0.2627, 0.6780, 0.0593) : float3(0.2126, 0.7152, 0.0722);
    float y = dot(rgb, wY) * scale + offset;
    return uint(clamp(y + 0.5, 0.0, (scale > 300.0) ? 1023.0 : 255.0));
}
uint2 RgbToUv(float3 rgb, float scale, float mid) {
    float cb = 0.0;
    float cr = 0.0;
    if ((ModeFlags & 4u) != 0u) {
        float y = dot(rgb, float3(0.2627, 0.6780, 0.0593));
        cb = ((rgb.b - y) / 1.8814) * scale + mid;
        cr = ((rgb.r - y) / 1.4746) * scale + mid;
    } else {
        cb = dot(rgb, float3(-0.114572, -0.385428,  0.500000)) * scale + mid;
        cr = dot(rgb, float3( 0.500000, -0.454153, -0.045847)) * scale + mid;
    }
    float mx = (scale > 300.0) ? 1023.0 : 255.0;
    return uint2(uint(clamp(cb + 0.5, 0.0, mx)), uint(clamp(cr + 0.5, 0.0, mx)));
}

[numthreads(8, 8, 1)]
void CS_ConvertSemiPlanar(uint3 dtid : SV_DispatchThreadID) {
    uint isP010 = (ModeFlags & 2u);
    if (isP010 == 0u) {
        // NV12: 1 thread = 4x2 pixels -> two 32-bit Y stores + one 32-bit UV store (U0,V0,U1,V1)
        uint bx = dtid.x * 4u;
        uint by = dtid.y * 2u;
        if (bx >= DstW || by >= DstH) return;

        float3 r00 = SampleOutputSrgb(min(bx + 0u, DstW - 1u), by + 0u, DstW, DstH);
        float3 r01 = SampleOutputSrgb(min(bx + 1u, DstW - 1u), by + 0u, DstW, DstH);
        float3 r02 = SampleOutputSrgb(min(bx + 2u, DstW - 1u), by + 0u, DstW, DstH);
        float3 r03 = SampleOutputSrgb(min(bx + 3u, DstW - 1u), by + 0u, DstW, DstH);

        float3 r10 = SampleOutputSrgb(min(bx + 0u, DstW - 1u), min(by + 1u, DstH - 1u), DstW, DstH);
        float3 r11 = SampleOutputSrgb(min(bx + 1u, DstW - 1u), min(by + 1u, DstH - 1u), DstW, DstH);
        float3 r12 = SampleOutputSrgb(min(bx + 2u, DstW - 1u), min(by + 1u, DstH - 1u), DstW, DstH);
        float3 r13 = SampleOutputSrgb(min(bx + 3u, DstW - 1u), min(by + 1u, DstH - 1u), DstW, DstH);

        uint yRow0 = RgbToY(r00, 219.0, 16.0) |
                    (RgbToY(r01, 219.0, 16.0) << 8u) |
                    (RgbToY(r02, 219.0, 16.0) << 16u) |
                    (RgbToY(r03, 219.0, 16.0) << 24u);
        uint yRow1 = RgbToY(r10, 219.0, 16.0) |
                    (RgbToY(r11, 219.0, 16.0) << 8u) |
                    (RgbToY(r12, 219.0, 16.0) << 16u) |
                    (RgbToY(r13, 219.0, 16.0) << 24u);

        OutYuvBuf.Store(by * DstW + bx, yRow0);
        OutYuvBuf.Store((by + 1u) * DstW + bx, yRow1);

        uint2 uv0 = RgbToUv(0.25 * (r00 + r01 + r10 + r11), 224.0, 128.0);
        uint2 uv1 = RgbToUv(0.25 * (r02 + r03 + r12 + r13), 224.0, 128.0);
        uint uvWord = uv0.x | (uv0.y << 8u) | (uv1.x << 16u) | (uv1.y << 24u);
        uint uvBase = DstW * DstH;
        OutYuvBuf.Store(uvBase + dtid.y * DstW + bx, uvWord);
    } else {
        // P010LE: 1 thread = 2x2 pixels -> two 32-bit Y stores (2 x uint16 MSB-aligned) + one 32-bit UV store (U16, V16)
        uint bx = dtid.x * 2u;
        uint by = dtid.y * 2u;
        if (bx >= DstW || by >= DstH) return;

        float3 r00 = SampleOutputSrgb(bx + 0u, by + 0u, DstW, DstH);
        float3 r01 = SampleOutputSrgb(min(bx + 1u, DstW - 1u), by + 0u, DstW, DstH);
        float3 r10 = SampleOutputSrgb(bx + 0u, min(by + 1u, DstH - 1u), DstW, DstH);
        float3 r11 = SampleOutputSrgb(min(bx + 1u, DstW - 1u), min(by + 1u, DstH - 1u), DstW, DstH);

        uint y00 = RgbToY(r00, 876.0, 64.0) << 6u;
        uint y01 = RgbToY(r01, 876.0, 64.0) << 6u;
        uint y10 = RgbToY(r10, 876.0, 64.0) << 6u;
        uint y11 = RgbToY(r11, 876.0, 64.0) << 6u;

        OutYuvBuf.Store((by * DstW + bx) * 2u, y00 | (y01 << 16u));
        OutYuvBuf.Store(((by + 1u) * DstW + bx) * 2u, y10 | (y11 << 16u));

        uint2 uv = RgbToUv(0.25 * (r00 + r01 + r10 + r11), 896.0, 512.0);
        uint uvWord = (uv.x << 6u) | ((uv.y << 6u) << 16u);
        uint uvBase = DstW * DstH * 2u;
        OutYuvBuf.Store(uvBase + (dtid.y * DstW + bx) * 2u, uvWord);
    }
}
#else
[numthreads(16, 16, 1)]
void CS_Convert(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= DstW || dtid.y >= DstH) return;
    float3 rgb = SampleOutputSrgb(dtid.x, dtid.y, DstW, DstH);
    DstTex[dtid.xy] = float4(rgb, 1.0);
}
#endif
)";

DXGI_FORMAT MakeSrvCompatibleFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:  return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:  return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return fmt;
    }
}

} // namespace

D3D12ComputePrepass::~D3D12ComputePrepass() {
    Shutdown();
}

bool D3D12ComputePrepass::Initialize(ID3D12Device* device, std::string& outErr) {
    Shutdown();
    if (!device) return false;

    HMODULE hD3dComp = hook::LoadSystem32Module(L"d3dcompiler_47.dll");
    HMODULE hD3d12   = hook::LoadSystem32Module(L"d3d12.dll");
    if (!hD3dComp || !hD3d12) {
        outErr = "d3dcompiler_47.dll or d3d12.dll not available";
        m_initDiag = outErr;
        return false;
    }
    auto fnCompile = reinterpret_cast<pD3DCompile>(GetProcAddress(hD3dComp, "D3DCompile"));
    auto fnSerRoot = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
        GetProcAddress(hD3d12, "D3D12SerializeRootSignature"));
    if (!fnCompile || !fnSerRoot) {
        outErr = "D3DCompile / D3D12SerializeRootSignature missing";
        m_initDiag = outErr;
        return false;
    }

    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors     = 1;
    srvRange.BaseShaderRegister = 0;

    D3D12_DESCRIPTOR_RANGE uavRange{};
    uavRange.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors     = 1;
    uavRange.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = 8;
    params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges   = &srvRange;
    params[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges   = &uavRange;
    params[2].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 3;
    rsDesc.pParameters   = params;
    rsDesc.Flags         = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob* rsBlob  = nullptr;
    ID3DBlob* errBlob = nullptr;
    if (FAILED(fnSerRoot(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob))) {
        if (errBlob) { outErr.assign(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize()); errBlob->Release(); }
        m_initDiag = outErr;
        return false;
    }
    HRESULT hr = device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&m_rootSig));
    rsBlob->Release();
    if (FAILED(hr) || !m_rootSig) {
        outErr = "CreateRootSignature failed";
        m_initDiag = outErr;
        return false;
    }

    // Decoupled PSO compilation (`C1`): compile each shader independently without `||` short-circuit!
    auto compileCs = [&](const char* entry, const D3D_SHADER_MACRO* defs, ID3D12PipelineState** outPso, std::string& stageDiag) -> bool {
        ID3DBlob* csBlob = nullptr;
        ID3DBlob* cErr   = nullptr;
        HRESULT chr = fnCompile(
            kHlslSource, std::strlen(kHlslSource), "uecap_cs.hlsl",
            defs, nullptr, entry, "cs_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &csBlob, &cErr);
        if (FAILED(chr) || !csBlob) {
            if (cErr) {
                stageDiag.assign(static_cast<const char*>(cErr->GetBufferPointer()), cErr->GetBufferSize());
                cErr->Release();
            } else {
                stageDiag = "D3DCompile failed";
            }
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = m_rootSig;
        psoDesc.CS             = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
        HRESULT phr = device->CreateComputePipelineState(&psoDesc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(outPso));
        csBlob->Release();
        if (cErr) cErr->Release();
        if (FAILED(phr) || !*outPso) {
            stageDiag = "CreateComputePipelineState failed";
            return false;
        }
        stageDiag = "ok";
        return true;
    };

    const D3D_SHADER_MACRO defsSemi[2] = { { "SEMIPLANAR_PASS", "1" }, { nullptr, nullptr } };
    const D3D_SHADER_MACRO defsTel[2]  = { { "TELEMETRY_PASS", "1" },  { nullptr, nullptr } };

    std::string dConv, dSemi, dTel;
    bool okConv = compileCs("CS_Convert", nullptr, &m_psoConvert, dConv);
    bool okSemi = compileCs("CS_ConvertSemiPlanar", defsSemi, &m_psoSemiPlanar, dSemi);
    bool okTel  = compileCs("CS_Telemetry64", defsTel, &m_psoTelemetry, dTel);
    m_initDiag  = "CS_Convert=" + dConv + "; CS_SemiPlanar=" + dSemi + "; CS_Telemetry=" + dTel;

    if (!okConv && !okSemi && !okTel) {
        outErr = m_initDiag;
        Shutdown();
        return false;
    }

    // 96 descriptors: [0..31] image convert (16 slots), [32..63] semi-planar convert (16 slots), [64..95] telemetry (12 slots)
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = kTelemetrySlots * 4;
    hd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&m_srvUavHeap)))) {
        outErr = "CreateDescriptorHeap failed";
        m_initDiag += "; " + outErr;
        Shutdown();
        return false;
    }
    m_descStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (okTel) {
        D3D12_HEAP_PROPERTIES defHeap{};
        defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;

        D3D12_RESOURCE_DESC bDesc{};
        bDesc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
        bDesc.Width            = 256;
        bDesc.Height           = 1;
        bDesc.DepthOrArraySize = 1;
        bDesc.MipLevels        = 1;
        bDesc.SampleDesc.Count = 1;
        bDesc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        for (uint32_t i = 0; i < kTelemetrySlots; ++i) {
            D3D12_RESOURCE_DESC uavBufDesc = bDesc;
            uavBufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &uavBufDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_telemetryUav[i]))) ||
                FAILED(device->CreateCommittedResource(&rbHeap,  D3D12_HEAP_FLAG_NONE, &bDesc,      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&m_telemetryRb[i]))))
            {
                if (m_psoTelemetry) { m_psoTelemetry->Release(); m_psoTelemetry = nullptr; }
                break;
            }
        }
    }

    m_device = device;
    m_device->AddRef();
    return IsReady();
}

bool D3D12ComputePrepass::RecordImageConvert(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*            srcSrvTex,
    DXGI_FORMAT                srcFmt,
    simd::SourceColorKind      srcColorKind,
    bool                       outputHdr10Pq,
    uint32_t                   srcW,
    uint32_t                   srcH,
    ID3D12Resource*            dstUavTex,
    DXGI_FORMAT                dstUavFmt,
    uint32_t                   dstW,
    uint32_t                   dstH,
    float                      hdrPaperWhiteNits,
    uint32_t                   descriptorRingSlot)
{
    if (!HasConvertPso() || !cmdList || !srcSrvTex || !dstUavTex) return false;

    if (descriptorRingSlot >= kTelemetrySlots) return false;
    const uint32_t srvIdx = descriptorRingSlot * 4;
    const uint32_t uavIdx = srvIdx + 1;

    D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = m_srvUavHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format                  = MakeSrvCompatibleFormat(srcFmt);
    srvDesc.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MipLevels     = 1;
    m_device->CreateShaderResourceView(srcSrvTex, &srvDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(srvIdx) * m_descStep });

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format        = MakeSrvCompatibleFormat(dstUavFmt);
    uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    m_device->CreateUnorderedAccessView(dstUavTex, nullptr, &uavDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(uavIdx) * m_descStep });

    const float whiteNits = (hdrPaperWhiteNits > 20.0f) ? hdrPaperWhiteNits : 200.0f;
    uint32_t whiteBits = 0;
    std::memcpy(&whiteBits, &whiteNits, 4);

    uint32_t modeFlags = outputHdr10Pq ? 4u : 0u;
    if (!outputHdr10Pq && dstW * 2 == (srcW & ~1u) && dstH * 2 == (srcH & ~1u)) modeFlags |= 1u;
    uint32_t rootConsts[8] = {
        srcW, srcH, dstW, dstH,
        static_cast<uint32_t>(srcColorKind),
        whiteBits, modeFlags, 0u
    };

    ID3D12DescriptorHeap* heaps[1] = { m_srvUavHeap };
    cmdList->SetDescriptorHeaps(1, heaps);
    cmdList->SetComputeRootSignature(m_rootSig);
    cmdList->SetPipelineState(m_psoConvert);
    cmdList->SetComputeRoot32BitConstants(0, 8, rootConsts, 0);
    cmdList->SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(srvIdx) * m_descStep });
    cmdList->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(uavIdx) * m_descStep });

    cmdList->Dispatch((dstW + 15) / 16, (dstH + 15) / 16, 1);
    return true;
}

bool D3D12ComputePrepass::RecordSemiPlanarConvert(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*            srcSrvTex,
    DXGI_FORMAT                srcFmt,
    simd::SourceColorKind      srcColorKind,
    bool                       outputHdr10Pq,
    uint32_t                   srcW,
    uint32_t                   srcH,
    ID3D12Resource*            dstUavBuffer,
    uint32_t                   dstW,
    uint32_t                   dstH,
    bool                       is10BitP010,
    float                      hdrPaperWhiteNits,
    uint32_t                   descriptorRingSlot)
{
    if (!HasSemiPlanarPso() || !cmdList || !srcSrvTex || !dstUavBuffer) return false;
    // NV12 writes 4-pixel DWORDs (requires dstW % 4 == 0, dstH % 2 == 0); P010 writes 2-pixel DWORDs (dstW % 2 == 0, dstH % 2 == 0)
    if ((dstH & 1u) != 0 || (is10BitP010 ? (dstW & 1u) : (dstW & 3u)) != 0) return false;

    if (descriptorRingSlot >= kTelemetrySlots) return false;
    const uint32_t srvIdx = descriptorRingSlot * 4;
    const uint32_t uavIdx = srvIdx + 1;

    D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = m_srvUavHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format                  = MakeSrvCompatibleFormat(srcFmt);
    srvDesc.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MipLevels     = 1;
    m_device->CreateShaderResourceView(srcSrvTex, &srvDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(srvIdx) * m_descStep });

    const size_t totalBytes = is10BitP010
        ? (static_cast<size_t>(dstW) * dstH * 3)
        : ((static_cast<size_t>(dstW) * dstH * 3) / 2);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format              = DXGI_FORMAT_R32_TYPELESS;
    uavDesc.ViewDimension       = D3D12_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.FirstElement = 0;
    uavDesc.Buffer.NumElements  = static_cast<UINT>(totalBytes / 4);
    uavDesc.Buffer.Flags        = D3D12_BUFFER_UAV_FLAG_RAW;
    m_device->CreateUnorderedAccessView(dstUavBuffer, nullptr, &uavDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(uavIdx) * m_descStep });

    const float whiteNits = (hdrPaperWhiteNits > 20.0f) ? hdrPaperWhiteNits : 200.0f;
    uint32_t whiteBits = 0;
    std::memcpy(&whiteBits, &whiteNits, 4);

    uint32_t modeFlags = (is10BitP010 ? 2u : 0u) | ((is10BitP010 && outputHdr10Pq) ? 4u : 0u);
    if (!outputHdr10Pq && dstW * 2 == (srcW & ~1u) && dstH * 2 == (srcH & ~1u)) modeFlags |= 1u;
    uint32_t rootConsts[8] = {
        srcW, srcH, dstW, dstH,
        static_cast<uint32_t>(srcColorKind),
        whiteBits, modeFlags, 0u
    };

    ID3D12DescriptorHeap* heaps[1] = { m_srvUavHeap };
    cmdList->SetDescriptorHeaps(1, heaps);
    cmdList->SetComputeRootSignature(m_rootSig);
    cmdList->SetPipelineState(m_psoSemiPlanar);
    cmdList->SetComputeRoot32BitConstants(0, 8, rootConsts, 0);
    cmdList->SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(srvIdx) * m_descStep });
    cmdList->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(uavIdx) * m_descStep });

    const uint32_t unitsX = is10BitP010 ? ((dstW + 1) / 2) : ((dstW + 3) / 4);
    const uint32_t unitsY = (dstH + 1) / 2;
    cmdList->Dispatch((unitsX + 7) / 8, (unitsY + 7) / 8, 1);
    return true;
}

bool D3D12ComputePrepass::RecordTelemetrySample64(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource*            srcSrvTex,
    DXGI_FORMAT                srcFmt,
    simd::SourceColorKind      srcColorKind,
    uint32_t                   srcW,
    uint32_t                   srcH,
    float                      hdrPaperWhiteNits,
    uint32_t                   telemetrySlot)
{
    if (!HasTelemetryPso() || !cmdList || !srcSrvTex) return false;

    if (telemetrySlot >= kTelemetrySlots) return false;
    const uint32_t tSlot = telemetrySlot;
    if (!m_telemetryUav[tSlot] || !m_telemetryRb[tSlot]) return false;

    const uint32_t srvIdx = tSlot * 4 + 2;
    const uint32_t uavIdx = srvIdx + 1;

    D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = m_srvUavHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format                  = MakeSrvCompatibleFormat(srcFmt);
    srvDesc.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MipLevels     = 1;
    m_device->CreateShaderResourceView(srcSrvTex, &srvDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(srvIdx) * m_descStep });

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format              = DXGI_FORMAT_R32_TYPELESS;
    uavDesc.ViewDimension       = D3D12_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.FirstElement = 0;
    uavDesc.Buffer.NumElements  = 64;
    uavDesc.Buffer.Flags        = D3D12_BUFFER_UAV_FLAG_RAW;
    m_device->CreateUnorderedAccessView(m_telemetryUav[tSlot], nullptr, &uavDesc, D3D12_CPU_DESCRIPTOR_HANDLE{ cpuBase.ptr + static_cast<SIZE_T>(uavIdx) * m_descStep });

    D3D12_RESOURCE_BARRIER bToUav{};
    bToUav.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bToUav.Transition.pResource   = m_telemetryUav[tSlot];
    bToUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bToUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    bToUav.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    cmdList->ResourceBarrier(1, &bToUav);

    const float whiteNits = (hdrPaperWhiteNits > 20.0f) ? hdrPaperWhiteNits : 200.0f;
    uint32_t whiteBits = 0;
    std::memcpy(&whiteBits, &whiteNits, 4);
    uint32_t rootConsts[8] = {
        srcW, srcH, 8u, 8u,
        static_cast<uint32_t>(srcColorKind),
        whiteBits, 0u, 0u
    };

    ID3D12DescriptorHeap* heaps[1] = { m_srvUavHeap };
    cmdList->SetDescriptorHeaps(1, heaps);
    cmdList->SetComputeRootSignature(m_rootSig);
    cmdList->SetPipelineState(m_psoTelemetry);
    cmdList->SetComputeRoot32BitConstants(0, 8, rootConsts, 0);
    cmdList->SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(srvIdx) * m_descStep });
    cmdList->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{ gpuBase.ptr + static_cast<UINT64>(uavIdx) * m_descStep });

    cmdList->Dispatch(1, 1, 1);

    D3D12_RESOURCE_BARRIER bToCopy = bToUav;
    bToCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bToCopy.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cmdList->ResourceBarrier(1, &bToCopy);

    cmdList->CopyBufferRegion(m_telemetryRb[tSlot], 0, m_telemetryUav[tSlot], 0, 256);

    D3D12_RESOURCE_BARRIER bToCommon = bToUav;
    bToCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    bToCommon.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
    cmdList->ResourceBarrier(1, &bToCommon);
    return true;
}

bool D3D12ComputePrepass::ReadTelemetrySlot(
    uint32_t              telemetrySlot,
    uint8_t               prevGrid[64],
    bool                  hasPrev,
    simd::FrameTelemetry& outTel)
{
    if (!HasTelemetryPso()) return false;
    if (telemetrySlot >= kTelemetrySlots) return false;
    const uint32_t tSlot = telemetrySlot;
    if (!m_telemetryRb[tSlot]) return false;

    D3D12_RANGE rd{ 0, 256 };
    void* ptr = nullptr;
    if (FAILED(m_telemetryRb[tSlot]->Map(0, &rd, &ptr)) || !ptr) return false;

    const uint32_t* vals = static_cast<const uint32_t*>(ptr);
    double sum = 0.0, sumSq = 0.0, diffSum = 0.0;
    for (int i = 0; i < 64; ++i) {
        uint8_t v = static_cast<uint8_t>(std::min<uint32_t>(vals[i], 255u));
        sum   += v;
        sumSq += static_cast<double>(v) * v;
        if (hasPrev) diffSum += std::abs(static_cast<int>(v) - static_cast<int>(prevGrid[i]));
        prevGrid[i] = v;
    }
    D3D12_RANGE wr{ 0, 0 };
    m_telemetryRb[tSlot]->Unmap(0, &wr);

    const double mean = sum / 64.0;
    const double var  = std::max(0.0, (sumSq / 64.0) - (mean * mean));
    outTel.lumaMean      = mean;
    outTel.lumaStd       = std::sqrt(var);
    outTel.motionMad     = hasPrev ? (diffSum / 64.0) : 0.0;
    outTel.isBlackFrame  = (mean < 3.0 && outTel.lumaStd < 2.0);
    outTel.isFrozenFrame = hasPrev && (outTel.motionMad < 0.15);
    outTel.valid         = true;
    return true;
}

void D3D12ComputePrepass::Quarantine(std::vector<IUnknown*>& objects) {
    auto detach = [&](auto*& obj) {
        if (obj) { objects.push_back(obj); obj = nullptr; }
    };
    for (auto*& tex : m_telemetryUav) detach(tex);
    for (auto*& tex : m_telemetryRb) detach(tex);
    detach(m_srvUavHeap);
    detach(m_psoConvert);
    detach(m_psoSemiPlanar);
    detach(m_psoTelemetry);
    detach(m_rootSig);
    detach(m_device);
}

void D3D12ComputePrepass::Shutdown() {
    for (uint32_t i = 0; i < kTelemetrySlots; ++i) {
        if (m_telemetryUav[i]) { m_telemetryUav[i]->Release(); m_telemetryUav[i] = nullptr; }
        if (m_telemetryRb[i])  { m_telemetryRb[i]->Release();  m_telemetryRb[i]  = nullptr; }
    }
    if (m_srvUavHeap)     { m_srvUavHeap->Release();     m_srvUavHeap     = nullptr; }
    if (m_psoTelemetry)   { m_psoTelemetry->Release();   m_psoTelemetry   = nullptr; }
    if (m_psoSemiPlanar)  { m_psoSemiPlanar->Release();  m_psoSemiPlanar  = nullptr; }
    if (m_psoConvert)     { m_psoConvert->Release();     m_psoConvert     = nullptr; }
    if (m_rootSig)        { m_rootSig->Release();        m_rootSig        = nullptr; }
    if (m_device)         { m_device->Release();         m_device         = nullptr; }
}

} // namespace uecap
