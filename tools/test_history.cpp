// Offline check of the prior-frame fill: third-person orbit around a box ("Rico") in front of a textured background.
// Frame A is rendered and kept as history. Frame B is rendered AHEAD of the target camera (look-ahead bias) and
// warped back to it by NVIDIA's runtime; then csInpaint runs with and without history. Every result is compared
// with a ground-truth render from the target camera.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <nvsdk_ngx.h>
#include <cstdio>
#include <vector>
#include <string>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cmath>
using namespace DirectX;

static const UINT W = 1280, H = 720;
static XMMATRIX P;
static float boxZ = 3.f;
struct Cam { XMMATRIX C; };  // camera-to-world (rows = axes, row 3 = position), left-handed, looking +z
static Cam orbit(float deg) {  // orbit around the pivot at z = 3 (where the character stands)
    XMMATRIX R = XMMatrixRotationY(XMConvertToRadians(deg));
    XMVECTOR piv = XMVectorSet(0, 0, 3, 0);
    XMMATRIX C = R; C.r[3] = XMVectorSetW(piv - XMVector3TransformNormal(piv, R), 1);
    return {C};
}
static void render(const Cam& cam, std::vector<uint32_t>& col, std::vector<float>& dep) {
    col.resize(W * H); dep.resize(W * H);
    XMFLOAT4X4 Pf; XMStoreFloat4x4(&Pf, P);
    XMFLOAT4X4 C; XMStoreFloat4x4(&C, cam.C);
    for (UINT y = 0; y < H; y++) for (UINT x = 0; x < W; x++) {
        float nx = (x + 0.5f) / W * 2 - 1, ny = 1 - (y + 0.5f) / H * 2;
        float vx = nx / Pf._11, vy = ny / Pf._22;  // view-space direction with z = 1
        float dx = vx * C._11 + vy * C._21 + C._31, dy = vx * C._12 + vy * C._22 + C._32, dz = vx * C._13 + vy * C._23 + C._33;
        float ox = C._41, oy = C._42, oz = C._43;
        // view z of a hit = t * (direction's view z, which is 1) = t
        float t = (boxZ - oz) / dz, hx = ox + dx * t, hy = oy + dy * t;
        bool box = t > 0 && fabsf(hx) < 0.4f && fabsf(hy) < 0.6f;
        if (!box) { t = (50.f - oz) / dz; hx = ox + dx * t; hy = oy + dy * t; }
        XMVECTOR c = XMVector4Transform(XMVectorSet(0, 0, t, 1), P);
        dep[y * W + x] = XMVectorGetZ(c) / XMVectorGetW(c);
        uint32_t bg = (((int)floorf(hx * 1.5f) + (int)floorf(hy * 1.5f)) & 1) ? 0x00C08040u : 0x00406080u;
        bg += (uint32_t)(std::clamp(hx * 4 + 128.f, 0.f, 255.f)) << 8 & 0xFF00;  // gradient so misplacement shows
        col[y * W + x] = 0xFF000000u | (box ? 0x000000FFu : bg);
    }
}

int wmain(int argc, wchar_t** argv) {
    std::wstring dir = argv[1], hlsl = argv[2];
    float ahead = argc > 3 ? (float)_wtof(argv[3]) : 3.f;   // render this far ahead of the target
    boxZ = argc > 4 ? (float)_wtof(argv[4]) : 3.f;
    P = XMMatrixPerspectiveFovLH(XMConvertToRadians(60.f), float(W) / H, 1000.f, 0.1f);  // reversed depth
    IDXGIFactory1* fac; CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    IDXGIAdapter1 *ad, *nv = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; i++) { DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d); if (d.VendorId == 0x10DE && !nv) nv = ad; }
    ID3D11Device* dev; ID3D11DeviceContext* ctx; D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    D3D11CreateDevice(nv, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    const wchar_t* paths[] = {dir.c_str()};
    NVSDK_NGX_FeatureCommonInfo common{}; common.PathListInfo.Path = paths; common.PathListInfo.Length = 1;
    NVSDK_NGX_D3D11_Init(231313132ull, dir.c_str(), dev, &common, NVSDK_NGX_Version_API);
    NVSDK_NGX_Parameter* p; NVSDK_NGX_D3D11_AllocateParameters(&p);
    p->Set("Latewarp.Output.Width", W); p->Set("Latewarp.Output.Height", H);
    NVSDK_NGX_Handle* fh; if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D11_CreateFeature(ctx, NVSDK_NGX_Feature_Reserved15, p, &fh))) { printf("create failed\n"); return 1; }

    // history = frame rendered from the target-minus-something camera a moment ago (the hand was there)
    Cam camHist = orbit(-2.f), camTarget = orbit(0.f), camRender = orbit(ahead);
    std::vector<uint32_t> cH, cR, cT; std::vector<float> dH, dR, dT;
    render(camHist, cH, dH); render(camRender, cR, dR); render(camTarget, cT, dT);

    auto mk = [&](DXGI_FORMAT f, UINT bind, const void* data, D3D11_USAGE u = D3D11_USAGE_DEFAULT, UINT cpu = 0) {
        D3D11_TEXTURE2D_DESC d{W, H, 1, 1, f, {1, 0}, u, bind, cpu, 0}; D3D11_SUBRESOURCE_DATA s{data, W * 4, 0};
        ID3D11Texture2D* t; dev->CreateTexture2D(&d, data ? &s : nullptr, &t); return t; };
    auto color = mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, cR.data());
    auto depth = mk(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, dR.data());
    auto hist = mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, cH.data());
    auto warped = mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, nullptr);
    auto fixed = mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS, nullptr);
    auto rb = mk(DXGI_FORMAT_R8G8B8A8_UNORM, 0, nullptr, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);

    XMFLOAT4X4 Vr, Vt, Pf; XMStoreFloat4x4(&Pf, P);
    XMStoreFloat4x4(&Vr, XMMatrixInverse(nullptr, camRender.C)); XMStoreFloat4x4(&Vt, XMMatrixInverse(nullptr, camTarget.C));
    p->Set("Latewarp.HudlessColor", (ID3D11Resource*)color); p->Set("Depth", (ID3D11Resource*)depth); p->Set("Output", (ID3D11Resource*)warped);
    p->Set("Latewarp.WorldToViewMatrix", (void*)&Vt); p->Set("Latewarp.ViewToClipMatrix", (void*)&Pf);
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", (void*)&Vr); p->Set("Latewarp.PrevRenderedViewToClipMatrix", (void*)&Pf);
    p->Set("Latewarp.DepthInverted", 1u); p->Set("Latewarp.IsRenderedFrame", 0u);
    NVSDK_NGX_D3D11_EvaluateFeature(ctx, fh, p, nullptr);

    std::ifstream f(hlsl); std::stringstream ss; ss << f.rdbuf(); std::string src = ss.str();
    ID3DBlob *b, *e = nullptr;
    if (FAILED(D3DCompile(src.data(), src.size(), "s", nullptr, nullptr, "csInpaint", "cs_5_0", 0, 0, &b, &e))) { printf("%s\n", (char*)e->GetBufferPointer()); return 1; }
    ID3D11ComputeShader* cs; dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs);
    XMMATRIX VPr = XMLoadFloat4x4(&Vr) * P, VPt = XMLoadFloat4x4(&Vt) * P, VPh = XMMatrixInverse(nullptr, camHist.C) * P;
    struct { XMFLOAT4X4 m; float w, h, a, c; XMFLOAT4X4 invVPt, vpH; float on, decay, p0, p1; } cbd;
    XMStoreFloat4x4(&cbd.m, XMMatrixInverse(nullptr, VPr) * VPt); cbd.w = W; cbd.h = H; cbd.a = 16; cbd.c = 16;
    XMStoreFloat4x4(&cbd.invVPt, XMMatrixInverse(nullptr, VPt)); XMStoreFloat4x4(&cbd.vpH, VPh); cbd.decay = 0.93f; cbd.p0 = cbd.p1 = 0;
    D3D11_BUFFER_DESC bd{sizeof cbd, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ID3D11Buffer* cb; dev->CreateBuffer(&bd, nullptr, &cb);
    ID3D11ShaderResourceView *sW, *sH, *sD, *sHi; dev->CreateShaderResourceView(warped, nullptr, &sW); dev->CreateShaderResourceView(color, nullptr, &sH);
    dev->CreateShaderResourceView(depth, nullptr, &sD); dev->CreateShaderResourceView(hist, nullptr, &sHi);
    ID3D11UnorderedAccessView* uo; dev->CreateUnorderedAccessView(fixed, nullptr, &uo);
    D3D11_SAMPLER_DESC smp{}; smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; smp.MaxLOD = 1e9f;
    ID3D11SamplerState* smpState; dev->CreateSamplerState(&smp, &smpState);

    auto compare = [&](ID3D11Texture2D* t, const char* name, const char* file) {
        ctx->CopyResource(rb, t); D3D11_MAPPED_SUBRESOURCE m; ctx->Map(rb, 0, D3D11_MAP_READ, 0, &m);
        long bad = 0, badNearBox = 0; std::vector<uint8_t> rgb(W * H * 3);
        for (UINT y = 0; y < H; y++) for (UINT x = 0; x < W; x++) {
            uint32_t v = ((uint32_t*)((uint8_t*)m.pData + y * m.RowPitch))[x], tv = cT[y * W + x];
            int d = 0; for (int k = 0; k < 3; k++) d = std::max(d, abs(int((v >> (8 * k)) & 255) - int((tv >> (8 * k)) & 255)));
            if (d > 48) { bad++; if (x > W / 2 - 200 && x < W / 2 + 200) badNearBox++; }
            rgb[(y * W + x) * 3] = v & 255; rgb[(y * W + x) * 3 + 1] = (v >> 8) & 255; rgb[(y * W + x) * 3 + 2] = (v >> 16) & 255;
        }
        ctx->Unmap(rb, 0);
        FILE* o = fopen(file, "wb"); fprintf(o, "P6 %u %u 255\n", W, H); fwrite(rgb.data(), 1, rgb.size(), o); fclose(o);
        printf("%-34s wrong pixels vs truth: %6ld total, %6ld around the character\n", name, bad, badNearBox);
    };
    auto runInpaint = [&](bool useHist) {
        cbd.on = useHist ? 1.f : 0.f;
        D3D11_MAPPED_SUBRESOURCE mp; ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp); memcpy(mp.pData, &cbd, sizeof cbd); ctx->Unmap(cb, 0);
        ID3D11ShaderResourceView* srvs[5] = {sW, sH, sD, nullptr, useHist ? sHi : nullptr};
        ctx->CSSetShader(cs, nullptr, 0); ctx->CSSetConstantBuffers(0, 1, &cb); ctx->CSSetShaderResources(0, 5, srvs);
        ctx->CSSetSamplers(0, 1, &smpState); ctx->CSSetUnorderedAccessViews(0, 1, &uo, nullptr);
        ctx->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
    };
    printf("render %.1f deg ahead of the target, character at %.1f m\n", ahead, boxZ);
    compare(color, "no warp (render as is)", "h_nowarp.ppm");
    compare(warped, "NVIDIA runtime only", "h_runtime.ppm");
    runInpaint(false); compare(fixed, "runtime + in-paint", "h_inpaint.ppm");
    runInpaint(true); compare(fixed, "runtime + in-paint + prior frame", "h_history.ppm");
    {   // truth image
        std::vector<uint8_t> rgb(W * H * 3);
        for (UINT i = 0; i < W * H; i++) { rgb[i * 3] = cT[i] & 255; rgb[i * 3 + 1] = (cT[i] >> 8) & 255; rgb[i * 3 + 2] = (cT[i] >> 16) & 255; }
        FILE* o = fopen("h_truth.ppm", "wb"); fprintf(o, "P6 %u %u 255\n", W, H); fwrite(rgb.data(), 1, rgb.size(), o); fclose(o);
    }
    return 0;
}
