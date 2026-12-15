// capture_dxgi.h  DXGI Desktop Duplication capture
// More stable than WGC: no DWM composition artifacts.
// Frame is the GPU backbuffer copy, not a compositor snapshot.
#pragma once
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstdio>

struct DXGICapture {
    ID3D11Device*           d3dDev    = nullptr;
    ID3D11DeviceContext*    d3dCtx    = nullptr;
    IDXGIOutputDuplication* dupl      = nullptr;
    ID3D11Texture2D*        stagingTex = nullptr;

    // HDR desktop frames are scRGB FP16. Convert on the GPU before exposing
    // BGRA8 bytes to the existing OpenGL upload path.
    ID3D11Texture2D* hdrInput = nullptr;
    ID3D11ShaderResourceView* hdrInputView = nullptr;
    ID3D11Texture2D* hdrOutput = nullptr;
    ID3D11UnorderedAccessView* hdrOutputView = nullptr;
    ID3D11ComputeShader* hdrShader = nullptr;
    ID3D11Buffer* hdrConstants = nullptr;
    HMONITOR monitor = nullptr;
    float sdrWhiteScale = 1.0f;
    bool hdrActive = false;
    bool whiteLevelKnown = false;
    ULONGLONG lastColorPoll = 0;
    DXGI_FORMAT lastInputFormat = DXGI_FORMAT_UNKNOWN;
    bool conversionErrorLogged = false;

    int width  = 0;
    int height = 0;
    bool active = false;
};

void DXGI_SetDebugLog(FILE* log);

// hMon=nullptr → fallback to primary monitor
bool DXGI_Init(DXGICapture& dxgi, HMONITOR hMon);
ID3D11Texture2D* DXGI_GetFrame(DXGICapture& dxgi);
void DXGI_ReleaseFrame(DXGICapture& dxgi);
bool DXGI_CopyToStaging(DXGICapture& dxgi, ID3D11Texture2D* srcTex,
                        D3D11_MAPPED_SUBRESOURCE& mapped);
void DXGI_UnmapStaging(DXGICapture& dxgi);
void DXGI_Release(DXGICapture& dxgi);
