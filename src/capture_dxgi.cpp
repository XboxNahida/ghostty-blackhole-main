// DXGI Desktop Duplication with per-monitor HDR-to-SDR desktop conversion.
#include "capture_dxgi.h"
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <vector>
#include <cstdarg>
#include <cstring>
#include <cmath>

static FILE* g_dxgiLog = nullptr;
void DXGI_SetDebugLog(FILE* log) { g_dxgiLog = log; }
static void Log(const char* format, ...) {
    va_list args; va_start(args, format);
    vfprintf(g_dxgiLog ? g_dxgiLog : stderr, format, args);
    va_end(args); fflush(g_dxgiLog ? g_dxgiLog : stderr);
}
template<class T> static void Release(T*& resource) {
    if (resource) { resource->Release(); resource = nullptr; }
}
static void ReleaseFrameResources(DXGICapture& d) {
    Release(d.stagingTex); Release(d.hdrInputView); Release(d.hdrInput);
    Release(d.hdrOutputView); Release(d.hdrOutput);
    d.lastInputFormat = DXGI_FORMAT_UNKNOWN;
}

// scRGB 1.0 is 80 nits. Captured SDR pixels already have Windows' SDR-white
// multiplier applied; undo it once before returning them to an SDR window.
// https://learn.microsoft.com/windows/win32/api/wingdi/ns-wingdi-displayconfig_sdr_white_level
static bool ReadWhiteLevel(HMONITOR monitor, float& scale) {
    MONITORINFOEXW mi = {}; mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(monitor, &mi)) return false;
    for (int retry = 0; retry < 3; ++retry) {
        UINT32 pathCount = 0, modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS) return false;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        LONG result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (result == ERROR_INSUFFICIENT_BUFFER) continue;
        if (result != ERROR_SUCCESS) return false;
        for (UINT32 i = 0; i < pathCount; ++i) {
            const auto& path = paths[i];
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {};
            source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            source.header.size = sizeof(source);
            source.header.adapterId = path.sourceInfo.adapterId;
            source.header.id = path.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || _wcsicmp(mi.szDevice, source.viewGdiDeviceName) != 0) continue;
            DISPLAYCONFIG_SDR_WHITE_LEVEL white = {};
            white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            white.header.size = sizeof(white);
            white.header.adapterId = path.targetInfo.adapterId;
            white.header.id = path.targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel > 0) {
                scale = static_cast<float>(white.SDRWhiteLevel) / 1000.0f;
                return true;
            }
        }
        return false;
    }
    return false;
}
static void PollWhiteLevel(DXGICapture& d, bool force = false) {
    if (!d.monitor) return;
    const ULONGLONG now = GetTickCount64();
    if (!force && now - d.lastColorPoll < 1000) return;
    d.lastColorPoll = now;
    float scale = d.sdrWhiteScale;
    const bool known = ReadWhiteLevel(d.monitor, scale);
    if (!d.hdrActive) scale = 1.0f;
    if (force || known != d.whiteLevelKnown || (known && std::fabs(scale - d.sdrWhiteScale) > 0.0001f)) {
        if (known || !d.hdrActive) d.sdrWhiteScale = scale;
        d.whiteLevelKnown = known;
        Log("[DXGI][Color] HDR=%d SDR-white=%.2f nits scale=%.4f query=%s\n", d.hdrActive ? 1 : 0,
            d.sdrWhiteScale * 80.0f, d.sdrWhiteScale, known ? "OK" : "unavailable (80-nit default or last known value)");
    }
}
static HRESULT CreateDuplication(DXGICapture& d, IDXGIOutput* output) {
    d.hdrActive = false;
    IDXGIOutput6* output6 = nullptr;
    if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&output6)))) {
        DXGI_OUTPUT_DESC1 desc = {};
        if (SUCCEEDED(output6->GetDesc1(&desc))) {
            d.hdrActive = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            Log("[DXGI][Color] Output color-space=%d bits=%u HDR=%d\n", static_cast<int>(desc.ColorSpace), desc.BitsPerColor, d.hdrActive ? 1 : 0);
        }
        output6->Release();
    }
    PollWhiteLevel(d, true);
    IDXGIOutput5* output5 = nullptr;
    HRESULT hr = output->QueryInterface(__uuidof(IDXGIOutput5), reinterpret_cast<void**>(&output5));
    if (SUCCEEDED(hr)) {
        // Retain HDR information as FP16; keep BGRA8 for SDR. Not requesting
        // HDR10 avoids having to separately decode PQ/BT.2020 pixels.
        const DXGI_FORMAT formats[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM };
        hr = output5->DuplicateOutput1(d.d3dDev, 0, 2, formats, &d.dupl);
        output5->Release();
        if (SUCCEEDED(hr)) { Log("[DXGI] DuplicateOutput1 ready (FP16/BGRA8)\n"); return hr; }
        Log("[DXGI][WARN] DuplicateOutput1 failed: 0x%08X; trying legacy capture\n", static_cast<unsigned>(hr));
    }
    IDXGIOutput1* output1 = nullptr;
    hr = output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&output1));
    if (FAILED(hr)) return hr;
    hr = output1->DuplicateOutput(d.d3dDev, &d.dupl);
    output1->Release();
    if (SUCCEEDED(hr) && d.hdrActive) Log("[DXGI][WARN] Legacy HDR capture may clip colors; FP16 capture unavailable\n");
    return hr;
}

bool DXGI_Init(DXGICapture& d, HMONITOR hMon) {
    d.active = false;
    d.monitor = hMon ? hMon : MonitorFromWindow(nullptr, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(d.monitor, &mi)) return false;
    d.width = mi.rcMonitor.right - mi.rcMonitor.left;
    d.height = mi.rcMonitor.bottom - mi.rcMonitor.top;
    // A D3D device must use the adapter connected to the selected monitor.
    IDXGIFactory1* factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory));
    if (FAILED(hr)) return false;
    IDXGIAdapter1* selectedAdapter = nullptr;
    IDXGIOutput* selectedOutput = nullptr;
    for (UINT a = 0; !selectedOutput; ++a) {
        IDXGIAdapter1* adapter = nullptr;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND || !adapter) break;
        for (UINT o = 0; ; ++o) {
            IDXGIOutput* output = nullptr;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND || !output) break;
            DXGI_OUTPUT_DESC desc = {};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == d.monitor) {
                selectedOutput = output; selectedAdapter = adapter; break;
            }
            output->Release();
        }
        if (!selectedOutput) adapter->Release();
    }
    factory->Release();
    if (!selectedOutput) return false;
    D3D_FEATURE_LEVEL featureLevel;
    hr = D3D11CreateDevice(selectedAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                          nullptr, 0, D3D11_SDK_VERSION, &d.d3dDev, &featureLevel, &d.d3dCtx);
    selectedAdapter->Release();
    if (SUCCEEDED(hr)) hr = CreateDuplication(d, selectedOutput);
    selectedOutput->Release();
    if (FAILED(hr)) { Log("[DXGI] Initialization failed: 0x%08X\n", static_cast<unsigned>(hr)); DXGI_Release(d); return false; }
    d.active = true;
    Log("[DXGI] Capture ready: %dx%d\n", d.width, d.height);
    return true;
}
static bool DXGI_Reinit(DXGICapture& d) {
    Release(d.dupl); ReleaseFrameResources(d);
    IDXGIDevice* device = nullptr;
    IDXGIAdapter* adapter = nullptr;
    HRESULT hr = d.d3dDev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&device));
    if (FAILED(hr)) return false;
    hr = device->GetAdapter(&adapter); device->Release();
    if (FAILED(hr)) return false;
    IDXGIOutput* selected = nullptr;
    for (UINT i = 0; ; ++i) {
        IDXGIOutput* output = nullptr;
        if (adapter->EnumOutputs(i, &output) == DXGI_ERROR_NOT_FOUND || !output) break;
        DXGI_OUTPUT_DESC desc = {};
        if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == d.monitor) { selected = output; break; }
        output->Release();
    }
    adapter->Release();
    if (!selected) return false;
    hr = CreateDuplication(d, selected); selected->Release();
    return SUCCEEDED(hr);
}
ID3D11Texture2D* DXGI_GetFrame(DXGICapture& d) {
    if (!d.active || !d.dupl) return nullptr;
    IDXGIResource* resource = nullptr;
    DXGI_OUTDUPL_FRAME_INFO info = {};
    HRESULT hr = d.dupl->AcquireNextFrame(100, &info, &resource);
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        if (!DXGI_Reinit(d)) { d.active = false; return nullptr; }
        hr = d.dupl->AcquireNextFrame(100, &info, &resource);
    }
    if (FAILED(hr)) return nullptr;
    ID3D11Texture2D* texture = nullptr;
    hr = resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture)); resource->Release();
    if (FAILED(hr)) d.dupl->ReleaseFrame();
    return texture;
}
void DXGI_ReleaseFrame(DXGICapture& d) { if (d.dupl) d.dupl->ReleaseFrame(); }

static const char* kHdrToDesktopShader = R"hlsl(
Texture2D<float4> source : register(t0);
RWTexture2D<float4> result : register(u0);
cbuffer Color : register(b0) { float inverseWhite; uint width; uint height; float unused; };
float encodeSRGB(float x) { return x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1.0 / 2.4) - 0.055; }
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    float3 rgbLinear = max(source.Load(int3(id.xy, 0)).rgb * inverseWhite, 0.0);
    // Leave the whole SDR range intact. Bound brighter HDR highlights as a
    // group, preserving RGB ratios rather than independently clipping white.
    rgbLinear /= max(1.0, max(rgbLinear.r, max(rgbLinear.g, rgbLinear.b)));
    float3 srgb = float3(encodeSRGB(rgbLinear.r), encodeSRGB(rgbLinear.g), encodeSRGB(rgbLinear.b));
    // RGBA8 has typed-UAV support; BGRA8 does not on all adapters. Swizzle
    // writes to provide the BGRA byte layout used by the OpenGL uploader.
    result[id.xy] = float4(saturate(srgb.bgr), 1.0);
}
)hlsl";
static HRESULT EnsureColorShader(DXGICapture& d) {
    if (d.hdrShader && d.hdrConstants) return S_OK;
    ID3DBlob* code = nullptr; ID3DBlob* errors = nullptr;
    HRESULT hr = D3DCompile(kHdrToDesktopShader, std::strlen(kHdrToDesktopShader), "blackhole-hdr-desktop", nullptr, nullptr,
                           "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        Log("[DXGI][Color] Shader compile failed: %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "unknown");
        Release(errors); Release(code); return hr;
    }
    Release(errors);
    hr = d.d3dDev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &d.hdrShader); code->Release();
    if (FAILED(hr)) return hr;
    D3D11_BUFFER_DESC desc = {}; desc.ByteWidth = 16; desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = d.d3dDev->CreateBuffer(&desc, nullptr, &d.hdrConstants);
    if (FAILED(hr)) Release(d.hdrShader);
    return hr;
}
static HRESULT EnsureFrameResources(DXGICapture& d, const D3D11_TEXTURE2D_DESC& input) {
    if (d.stagingTex && d.width == static_cast<int>(input.Width) && d.height == static_cast<int>(input.Height) && d.lastInputFormat == input.Format) return S_OK;
    ReleaseFrameResources(d);
    d.width = static_cast<int>(input.Width); d.height = static_cast<int>(input.Height);
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = input.Width; desc.Height = input.Height; desc.MipLevels = 1; desc.ArraySize = 1; desc.SampleDesc.Count = 1;
    HRESULT hr;
    if (input.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        hr = EnsureColorShader(d); if (FAILED(hr)) return hr;
        desc.Format = input.Format; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        hr = d.d3dDev->CreateTexture2D(&desc, nullptr, &d.hdrInput); if (FAILED(hr)) return hr;
        hr = d.d3dDev->CreateShaderResourceView(d.hdrInput, nullptr, &d.hdrInputView); if (FAILED(hr)) return hr;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        hr = d.d3dDev->CreateTexture2D(&desc, nullptr, &d.hdrOutput); if (FAILED(hr)) return hr;
        hr = d.d3dDev->CreateUnorderedAccessView(d.hdrOutput, nullptr, &d.hdrOutputView); if (FAILED(hr)) return hr;
    } else if (input.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        desc.Format = input.Format;
    } else {
        Log("[DXGI][Color] Unsupported input format %d; refusing to reinterpret pixels\n", static_cast<int>(input.Format)); return E_NOTIMPL;
    }
    desc.BindFlags = 0; desc.Usage = D3D11_USAGE_STAGING; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = d.d3dDev->CreateTexture2D(&desc, nullptr, &d.stagingTex); if (FAILED(hr)) return hr;
    d.lastInputFormat = input.Format;
    Log("[DXGI][Color] Input format=%d %dx%d; %s; staging=BGRA8 bytes\n", static_cast<int>(input.Format), d.width, d.height,
        input.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? "GPU scRGB / SDR-white -> sRGB" : "SDR byte-exact passthrough");
    return S_OK;
}
bool DXGI_CopyToStaging(DXGICapture& d, ID3D11Texture2D* srcTex, D3D11_MAPPED_SUBRESOURCE& mapped) {
    if (!d.active || !srcTex) return false;
    PollWhiteLevel(d);
    D3D11_TEXTURE2D_DESC input = {}; srcTex->GetDesc(&input);
    HRESULT hr = EnsureFrameResources(d, input);
    if (FAILED(hr)) {
        if (!d.conversionErrorLogged) { Log("[DXGI][Color] Frame conversion resources failed: 0x%08X\n", static_cast<unsigned>(hr)); d.conversionErrorLogged = true; }
        return false;
    }
    d.conversionErrorLogged = false;
    ID3D11Texture2D* ready = srcTex;
    if (input.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        // An SDR desktop has no HDR white multiplier, even if a previous HDR
        // session's value remains cached after a failed display query.
        const float whiteScale = d.hdrActive && d.sdrWhiteScale > 0.0f ? d.sdrWhiteScale : 1.0f;
        struct Constants { float inverseWhite; UINT width, height; float unused; } constants = {
            1.0f / whiteScale, input.Width, input.Height, 0.0f };
        d.d3dCtx->CopyResource(d.hdrInput, srcTex);
        d.d3dCtx->UpdateSubresource(d.hdrConstants, 0, nullptr, &constants, 0, 0);
        d.d3dCtx->CSSetShader(d.hdrShader, nullptr, 0);
        d.d3dCtx->CSSetShaderResources(0, 1, &d.hdrInputView);
        d.d3dCtx->CSSetUnorderedAccessViews(0, 1, &d.hdrOutputView, nullptr);
        d.d3dCtx->CSSetConstantBuffers(0, 1, &d.hdrConstants);
        d.d3dCtx->Dispatch((input.Width + 15) / 16, (input.Height + 15) / 16, 1);
        ID3D11ShaderResourceView* noInput = nullptr; ID3D11UnorderedAccessView* noOutput = nullptr;
        d.d3dCtx->CSSetShaderResources(0, 1, &noInput);
        d.d3dCtx->CSSetUnorderedAccessViews(0, 1, &noOutput, nullptr);
        d.d3dCtx->CSSetShader(nullptr, nullptr, 0);
        ready = d.hdrOutput;
    }
    d.d3dCtx->CopyResource(d.stagingTex, ready);
    return SUCCEEDED(d.d3dCtx->Map(d.stagingTex, 0, D3D11_MAP_READ, 0, &mapped));
}
void DXGI_UnmapStaging(DXGICapture& d) { if (d.stagingTex) d.d3dCtx->Unmap(d.stagingTex, 0); }
void DXGI_Release(DXGICapture& d) {
    ReleaseFrameResources(d); Release(d.hdrShader); Release(d.hdrConstants);
    Release(d.dupl); Release(d.d3dCtx); Release(d.d3dDev); d.active = false;
}
