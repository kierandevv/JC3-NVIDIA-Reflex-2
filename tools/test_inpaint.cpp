// Offline check of the in-paint pass: NVIDIA's runtime (D3D11) + csInpaint on a synthetic frame
// with a near red box in front of a far textured background, reversed depth, camera yaw.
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
using namespace DirectX;

int wmain(int argc, wchar_t** argv) {
    std::wstring dir = argv[1], hlsl = argv[2];
    float yaw = argc > 3 ? (float)_wtof(argv[3]) : 4.f;
    IDXGIFactory1* fac; CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    IDXGIAdapter1 *ad, *nv = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; i++) { DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d); if (d.VendorId == 0x10DE && !nv) nv = ad; }
    ID3D11Device* dev; ID3D11DeviceContext* ctx; D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    D3D11CreateDevice(nv, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    const wchar_t* paths[] = {dir.c_str()};
    NVSDK_NGX_FeatureCommonInfo common{}; common.PathListInfo.Path = paths; common.PathListInfo.Length = 1;
    NVSDK_NGX_D3D11_Init(231313132ull, dir.c_str(), dev, &common, NVSDK_NGX_Version_API);
    NVSDK_NGX_Parameter* p; NVSDK_NGX_D3D11_AllocateParameters(&p);
    const UINT W = 1280, H = 720;
    p->Set("Latewarp.Output.Width", W); p->Set("Latewarp.Output.Height", H);
    NVSDK_NGX_Handle* fh; if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D11_CreateFeature(ctx, NVSDK_NGX_Feature_Reserved15, p, &fh))) { printf("create failed\n"); return 1; }

    // camera: LH, reversed depth (near 0.1, far 1000 swapped)
    XMMATRIX P = XMMatrixPerspectiveFovLH(XMConvertToRadians(60.f), float(W) / H, 1000.f, 0.1f);
    XMFLOAT4X4 Pf; XMStoreFloat4x4(&Pf, P);
    std::vector<uint32_t> col(W * H); std::vector<float> dep(W * H);
    int redOrig = 0;
    for (UINT y = 0; y < H; y++) for (UINT x = 0; x < W; x++) {
        float nx = (x + 0.5f) / W * 2 - 1, ny = 1 - (y + 0.5f) / H * 2;
        // view ray at z=1
        float rx = nx / Pf._11, ry = ny / Pf._22;
        float zf = argc > 4 ? (float)_wtof(argv[4]) : 3.f;  // box depth; pivot stays at z=3
        bool box = fabsf(rx * zf) < 0.4f && fabsf(ry * zf) < 0.6f;
        float z = box ? zf : 50.f;
        XMVECTOR c = XMVector4Transform(XMVectorSet(rx * z, ry * z, z, 1), P);
        dep[y * W + x] = XMVectorGetZ(c) / XMVectorGetW(c);
        col[y * W + x] = box ? 0xFF0000FFu : (0xFF000000u | (((x / 16 + y / 16) & 1) ? 0x00C08040u : 0x00406080u));
        redOrig += box;
    }
    auto mk = [&](DXGI_FORMAT f, UINT bind, const void* data, D3D11_USAGE u = D3D11_USAGE_DEFAULT, UINT cpu = 0) {
        D3D11_TEXTURE2D_DESC d{W, H, 1, 1, f, {1, 0}, u, bind, cpu, 0}; D3D11_SUBRESOURCE_DATA s{data, W * 4, 0};
        ID3D11Texture2D* t; dev->CreateTexture2D(&d, data ? &s : nullptr, &t); return t; };
    auto color = mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, col.data());
    auto depth = mk(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, dep.data());
    auto warped = mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, nullptr);
    auto fixed = mk(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS, nullptr);
    auto rb = mk(DXGI_FORMAT_R8G8B8A8_UNORM, 0, nullptr, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);

    XMFLOAT4X4 Vr, Vt; XMStoreFloat4x4(&Vr, XMMatrixIdentity());
    {   // orbit around the box (pivot at z=3), like JC3's third-person camera around the player
        XMMATRIX R = XMMatrixRotationY(XMConvertToRadians(yaw));
        XMVECTOR piv = XMVectorSet(0, 0, 3, 0);
        XMVECTOR c = piv - XMVector3TransformNormal(piv, R);
        XMMATRIX C = R; C.r[3] = XMVectorSetW(c, 1);
        XMStoreFloat4x4(&Vt, XMMatrixInverse(nullptr, C));
    }
    p->Set("Latewarp.HudlessColor", (ID3D11Resource*)color); p->Set("Depth", (ID3D11Resource*)depth); p->Set("Output", (ID3D11Resource*)warped);
    p->Set("Latewarp.WorldToViewMatrix", (void*)&Vt); p->Set("Latewarp.ViewToClipMatrix", (void*)&Pf);
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", (void*)&Vr); p->Set("Latewarp.PrevRenderedViewToClipMatrix", (void*)&Pf);
    p->Set("Latewarp.DepthInverted", 1u); p->Set("Latewarp.IsRenderedFrame", 0u);
    printf("evaluate 0x%08X\n", NVSDK_NGX_D3D11_EvaluateFeature(ctx, fh, p, nullptr));

    std::ifstream f(hlsl); std::stringstream ss; ss << f.rdbuf(); std::string src = ss.str();
    ID3DBlob *b, *e = nullptr;
    if (FAILED(D3DCompile(src.data(), src.size(), "s", nullptr, nullptr, "csInpaint", "cs_5_0", 0, 0, &b, &e))) { printf("%s\n", (char*)e->GetBufferPointer()); return 1; }
    ID3D11ComputeShader* cs; dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs);
    XMMATRIX invM = XMMatrixInverse(nullptr, XMLoadFloat4x4(&Vr) * P) * (XMLoadFloat4x4(&Vt) * P);
    struct { XMFLOAT4X4 m; float w, h, a, c; } cbd; XMStoreFloat4x4(&cbd.m, invM); cbd.w = W; cbd.h = H; cbd.a = std::max(16.f, 3.f * fabsf(tanf(XMConvertToRadians(yaw))) * Pf._11 * W * 0.5f + 8.f); cbd.c = 16.f;
    D3D11_BUFFER_DESC bd{80, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0}; D3D11_SUBRESOURCE_DATA sd{&cbd};
    ID3D11Buffer* cb; dev->CreateBuffer(&bd, &sd, &cb);
    ID3D11ShaderResourceView *sW, *sH, *sD; dev->CreateShaderResourceView(warped, nullptr, &sW); dev->CreateShaderResourceView(color, nullptr, &sH); dev->CreateShaderResourceView(depth, nullptr, &sD);
    ID3D11UnorderedAccessView* uo; dev->CreateUnorderedAccessView(fixed, nullptr, &uo);
    ID3D11ShaderResourceView* srvs[4] = {sW, sH, sD, nullptr};
    D3D11_SAMPLER_DESC smp{}; smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; smp.MaxLOD = 1e9f; ID3D11SamplerState* smpState; dev->CreateSamplerState(&smp, &smpState); ctx->CSSetSamplers(0, 1, &smpState);
    ctx->CSSetShader(cs, nullptr, 0); ctx->CSSetConstantBuffers(0, 1, &cb); ctx->CSSetShaderResources(0, 4, srvs); ctx->CSSetUnorderedAccessViews(0, 1, &uo, nullptr);
    ctx->Dispatch((W + 7) / 8, (H + 7) / 8, 1);

    auto count = [&](ID3D11Texture2D* t, const char* name, const char* file) {
        ctx->CopyResource(rb, t); D3D11_MAPPED_SUBRESOURCE m; ctx->Map(rb, 0, D3D11_MAP_READ, 0, &m);
        int red = 0; std::vector<uint8_t> rgb(W * H * 3);
        for (UINT y = 0; y < H; y++) for (UINT x = 0; x < W; x++) {
            uint32_t v = ((uint32_t*)((uint8_t*)m.pData + y * m.RowPitch))[x];
            red += v == 0xFF0000FFu;
            rgb[(y * W + x) * 3] = v & 255; rgb[(y * W + x) * 3 + 1] = (v >> 8) & 255; rgb[(y * W + x) * 3 + 2] = (v >> 16) & 255;
        }
        ctx->Unmap(rb, 0);
        FILE* o = fopen(file, "wb"); fprintf(o, "P6 %u %u 255\n", W, H); fwrite(rgb.data(), 1, rgb.size(), o); fclose(o);
        printf("%-22s red pixels %6d (original frame %d, extra = ghost %+d)\n", name, red, redOrig, red - redOrig);
    };
    count(warped, "NVIDIA runtime only", "warp_runtime.ppm");
    count(fixed, "runtime + in-paint", "warp_inpaint.ppm");
    return 0;
}

