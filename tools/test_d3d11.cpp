// Standalone check: does nvngx_latewarp.dll warp through the NGX D3D11 path?
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <DirectXMath.h>
#include <nvsdk_ngx.h>
#include <cstdio>
#include <vector>
#include <cmath>
#include <string>
using namespace DirectX;

static const unsigned long long kAppId = 231313132ull;

int wmain(int argc, wchar_t** argv) {
    std::wstring dir = argc > 1 ? argv[1] : L".";
    ID3D11Device* dev; ID3D11DeviceContext* ctx;
    // pick NVIDIA adapter
    IDXGIFactory1* fac; CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    IDXGIAdapter1* ad = nullptr, *nv = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; i++) { DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d); if (d.VendorId == 0x10DE && !nv) nv = ad; else ad->Release(); }
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    HRESULT hr = D3D11CreateDevice(nv, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    printf("device hr=0x%08X\n", hr);
    const wchar_t* paths[] = {dir.c_str()};
    NVSDK_NGX_FeatureCommonInfo common{}; common.PathListInfo.Path = paths; common.PathListInfo.Length = 1;
    common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_VERBOSE;
    NVSDK_NGX_Result r = NVSDK_NGX_D3D11_Init(kAppId, dir.c_str(), dev, &common, NVSDK_NGX_Version_API);
    printf("D3D11_Init 0x%08X\n", r);
    NVSDK_NGX_FeatureDiscoveryInfo info{}; info.SDKVersion = NVSDK_NGX_Version_API; info.FeatureID = NVSDK_NGX_Feature_Reserved15;
    info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id; info.Identifier.v.ApplicationId = kAppId;
    info.ApplicationDataPath = dir.c_str(); info.FeatureInfo = &common;
    NVSDK_NGX_FeatureRequirement req{};
    r = NVSDK_NGX_D3D11_GetFeatureRequirements(nv, &info, &req);
    printf("GetFeatureRequirements 0x%08X supported=0x%X arch=0x%X\n", r, req.FeatureSupported, req.MinHWArchitecture);
    NVSDK_NGX_Parameter* p; r = NVSDK_NGX_D3D11_AllocateParameters(&p); printf("alloc 0x%08X\n", r);
    const UINT W = 1280, H = 720;
    p->Set("Latewarp.Output.Width", W); p->Set("Latewarp.Output.Height", H);
    NVSDK_NGX_Handle* fh = nullptr;
    r = NVSDK_NGX_D3D11_CreateFeature(ctx, NVSDK_NGX_Feature_Reserved15, p, &fh);
    printf("CreateFeature 0x%08X handle=%p\n", r, (void*)fh);
    if (NVSDK_NGX_FAILED(r)) return 1;

    // colour: per-pixel unique pattern; depth: constant 0.5 (reversed-Z irrelevant for pure rotation)
    std::vector<uint32_t> col(W * H); std::vector<float> dep(W * H, 0.5f);
    for (UINT y = 0; y < H; y++) for (UINT x = 0; x < W; x++) col[y * W + x] = 0xFF000000u | ((x & 0xFF)) | ((y & 0xFF) << 8) | (((x >> 8) | ((y >> 8) << 4)) << 16);
    auto mk = [&](DXGI_FORMAT f, UINT bind, const void* data, UINT pitch, D3D11_USAGE u = D3D11_USAGE_DEFAULT, UINT cpu = 0) {
        D3D11_TEXTURE2D_DESC d{W, H, 1, 1, f, {1, 0}, u, bind, cpu, 0}; D3D11_SUBRESOURCE_DATA s{data, pitch, 0};
        ID3D11Texture2D* t; HRESULT h = dev->CreateTexture2D(&d, data ? &s : nullptr, &t); if (FAILED(h)) printf("tex fail 0x%08X\n", h); return t; };
    ID3D11Texture2D* color = mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, col.data(), W * 4);
    ID3D11Texture2D* depth = mk(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, dep.data(), W * 4);
    ID3D11Texture2D* out = mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, nullptr, 0);
    ID3D11Texture2D* rb = mk(DXGI_FORMAT_R8G8B8A8_UNORM, 0, nullptr, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);

    XMFLOAT4X4 view0, proj, view1;
    XMStoreFloat4x4(&view0, XMMatrixIdentity());
    XMStoreFloat4x4(&proj, XMMatrixPerspectiveFovLH(XMConvertToRadians(60.f), float(W) / H, 0.1f, 1000.f));
    float yaw = argc > 2 ? (float)_wtof(argv[2]) : 4.f;
    XMStoreFloat4x4(&view1, XMMatrixInverse(nullptr, XMMatrixRotationY(XMConvertToRadians(yaw))));
    p->Set("Latewarp.HudlessColor", (ID3D11Resource*)color);
    p->Set("Depth", (ID3D11Resource*)depth);
    p->Set("Output", (ID3D11Resource*)out);
    p->Set("Latewarp.WorldToViewMatrix", (void*)&view1);
    p->Set("Latewarp.ViewToClipMatrix", (void*)&proj);
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", (void*)&view0);
    p->Set("Latewarp.PrevRenderedViewToClipMatrix", (void*)&proj);
    p->Set("Latewarp.DepthInverted", 0u);
    p->Set("Latewarp.IsRenderedFrame", 0u);
    p->Set("Latewarp.FrameID", 1u);
    double t0 = 0;
    r = NVSDK_NGX_D3D11_EvaluateFeature(ctx, fh, p, nullptr);
    printf("Evaluate 0x%08X\n", r);
    ctx->CopyResource(rb, out);
    D3D11_MAPPED_SUBRESOURCE m; ctx->Map(rb, 0, D3D11_MAP_READ, 0, &m);
    // measure horizontal shift at the centre row: find where centre source pixel landed
    int same = 0, shifted = 0, zero = 0; long dxSum = 0; int dxN = 0;
    for (UINT y = 100; y < H - 100; y += 37) for (UINT x = 200; x < W - 200; x += 41) {
        uint32_t v = ((uint32_t*)((uint8_t*)m.pData + y * m.RowPitch))[x];
        if (v == 0) { zero++; continue; }
        if (v == col[y * W + x]) same++; else shifted++;
        int sx = (v & 0xFF) | ((((v >> 16) & 0xF)) << 8); dxSum += sx - (int)x; dxN++;
    }
    printf("samples: same=%d changed=%d zero=%d  mean source-x offset=%.1f px (expect ~%.0f for %.1f deg yaw)\n", same, shifted, zero,
           dxN ? double(dxSum) / dxN : 0.0, tan(XMConvertToRadians(yaw)) * proj._11 * W / 2, yaw);
    ctx->Unmap(rb, 0);
    NVSDK_NGX_D3D11_ReleaseFeature(fh);
    NVSDK_NGX_D3D11_Shutdown1(dev);
    return 0;
}
