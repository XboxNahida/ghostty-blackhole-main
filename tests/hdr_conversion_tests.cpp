#include "capture_dxgi.h"
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <cstdint>
#include <cstring>
#include <cmath>

static void Require(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
static ID3D11Texture2D* Texture(DXGICapture& d, DXGI_FORMAT format, UINT width, UINT height, const void* data, UINT pitch) {
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width; desc.Height = height; desc.MipLevels = 1; desc.ArraySize = 1;
    desc.Format = format; desc.SampleDesc.Count = 1; desc.Usage = D3D11_USAGE_DEFAULT;
    D3D11_SUBRESOURCE_DATA initial = {}; initial.pSysMem = data; initial.SysMemPitch = pitch;
    ID3D11Texture2D* texture = nullptr;
    Require(SUCCEEDED(d.d3dDev->CreateTexture2D(&desc, &initial, &texture)), "create synthetic texture");
    return texture;
}
int main() {
    DXGICapture d;
    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &d.d3dDev, &level, &d.d3dCtx);
    Require(SUCCEEDED(hr), "create software D3D11 device");
    d.active = true; d.sdrWhiteScale = 2.0f; d.hdrActive = true;
    // IEEE binary16: 0, .5, 2, 4, -1, 1/512. Padding checks row-stride handling.
    const uint16_t pixels[10][4] = {
        {0,0,0,0x3c00}, {0x4000,0x4000,0x4000,0x3c00},
        {0x3800,0x3800,0x3800,0x3c00}, {0x4000,0,0,0x3c00},
        {0,0x4000,0,0x3c00}, {0,0,0x4000,0x3c00},
        {0x4400,0x4000,0,0x3c00}, {0xbc00,0x3800,0x4000,0x3c00},
        {0x36d9,0x36d9,0x36d9,0x3c00}, // sRGB 128 at 160-nit reference white
        {0x1800,0x1800,0x1800,0x3c00}  // 1/512: positive linear sRGB branch
    };
    std::vector<uint16_t> source(12 * 2 * 4, 0xdead);
    for (int y=0; y<2; ++y) std::memcpy(source.data()+y*12*4, pixels, sizeof(pixels));
    ID3D11Texture2D* hdr = Texture(d, DXGI_FORMAT_R16G16B16A16_FLOAT, 10, 2, source.data(), 96);
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    Require(DXGI_CopyToStaging(d, hdr, mapped), "convert FP16 GPU frame");
    const int expected[10][4] = {
        {0,0,0,255}, {255,255,255,255}, {137,137,137,255}, {0,0,255,255},
        {0,255,0,255}, {255,0,0,255}, {0,188,255,255}, {255,137,0,255}, {128,128,128,255},
        {3,3,3,255}
    };
    for(int y=0;y<2;++y) for(int x=0;x<10;++x) for(int c=0;c<4;++c) {
        int actual = static_cast<unsigned char*>(mapped.pData)[y*mapped.RowPitch+x*4+c];
        if(std::abs(actual-expected[x][c])>1) {
            std::fprintf(stderr,"Pixel(%d,%d) channel%d expected%d actual%d\n",x,y,c,expected[x][c],actual);
            Require(false,"known SDR colors and HDR highlight ratios");
        }
    }
    DXGI_UnmapStaging(d);
    // The live SDR-white slider can change without reallocating the texture.
    d.sdrWhiteScale = 4.0f;
    Require(DXGI_CopyToStaging(d, hdr, mapped), "refresh SDR-white constants");
    Require(std::abs(static_cast<int>(static_cast<unsigned char*>(mapped.pData)[4])-188)<=1,"updated white multiplier");
    DXGI_UnmapStaging(d);
    // No monitor is attached to this synthetic capture, so no display query
    // can replace the stale multiplier after an HDR-to-SDR transition.
    d.hdrActive = false;
    Require(DXGI_CopyToStaging(d, hdr, mapped), "convert FP16 SDR with a stale HDR white level");
    Require(std::abs(static_cast<int>(static_cast<unsigned char*>(mapped.pData)[2*4])-188)<=1,
            "FP16 SDR must ignore a cached HDR white multiplier");
    DXGI_UnmapStaging(d);
    d.hdrActive = true;
    const unsigned char sdrPixels[2][16] = {
        {13,58,233,17, 255,0,111,99, 0,0,0,255, 0xde,0xad,0xbe,0xef},
        {133,15,5,2, 22,111,187,42, 255,255,255,255, 0xde,0xad,0xbe,0xef}
    };
    ID3D11Texture2D* sdr = Texture(d, DXGI_FORMAT_B8G8R8A8_UNORM, 3, 2, sdrPixels, 16);
    Require(DXGI_CopyToStaging(d, sdr, mapped), "switch capture format and dimensions to SDR");
    for(int y=0;y<2;++y) Require(std::memcmp(static_cast<unsigned char*>(mapped.pData)+y*mapped.RowPitch,sdrPixels[y],12)==0,"SDR byte-exact passthrough");
    DXGI_UnmapStaging(d);
    d.sdrWhiteScale=2.0f;
    Require(DXGI_CopyToStaging(d,hdr,mapped),"switch back to HDR after resizing");
    Require(static_cast<unsigned char*>(mapped.pData)[4]==255,"HDR white after format recreation");
    DXGI_UnmapStaging(d);
    const float unsupportedPixels[4] = {0.0f, 0.5f, 1.0f, 1.0f};
    ID3D11Texture2D* unsupported = Texture(d, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1,
                                         unsupportedPixels, sizeof(unsupportedPixels));
    Require(!DXGI_CopyToStaging(d, unsupported, mapped), "reject unsupported capture format");
    Require(DXGI_CopyToStaging(d, hdr, mapped), "recover HDR conversion after rejected format");
    Require(static_cast<unsigned char*>(mapped.pData)[4]==255,"HDR white after format rejection recovery");
    DXGI_UnmapStaging(d);
    hdr->Release(); sdr->Release(); unsupported->Release(); DXGI_Release(d);
    Require(!d.active && !d.hdrInput && !d.hdrInputView && !d.hdrOutput && !d.hdrOutputView
            && !d.hdrShader && !d.hdrConstants && !d.stagingTex && !d.dupl && !d.d3dCtx && !d.d3dDev,
            "release all color resources");
    std::puts("PASS: GPU HDR conversion, black/gray/white/RGB, sRGB transfer branches, HDR highlights, negative clipping, padded rows, white-level updates, FP16 SDR with stale HDR white, SDR byte exactness, resize/format changes, unsupported-format recovery, cleanup.");
}
