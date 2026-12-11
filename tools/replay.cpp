// Offline replay of a real JC3 frame dump through the mod's GPU pipeline: player mask (stencil connected fill),
// NVIDIA's Frame Warp runtime, and the in-paint pass (no history). Mirrors buildCharacterMask()/doFrameWarp().
// usage: replay.exe <ngx dir> <shaders.hlsl> <dump prefix, e.g. D:\...\JC3Reflex2_dump1> <out prefix>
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
#include <map>
#include <algorithm>
using namespace DirectX;

static ID3D11Device* dev; static ID3D11DeviceContext* ctx;
static std::string src;
static ID3D11ComputeShader* cs(const char* e) {
    ID3DBlob *b, *err = nullptr;
    if (FAILED(D3DCompile(src.data(), src.size(), "s", nullptr, nullptr, e, "cs_5_0", 0, 0, &b, &err))) { printf("%s\n", (char*)err->GetBufferPointer()); exit(1); }
    ID3D11ComputeShader* c; dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &c); return c;
}
static bool readBmp(const std::wstring& p, int& W, int& H, std::vector<uint8_t>& rgb) {
    FILE* f = _wfopen(p.c_str(), L"rb"); if (!f) return false;
    BITMAPFILEHEADER fh; BITMAPINFOHEADER ih; fread(&fh, sizeof fh, 1, f); fread(&ih, sizeof ih, 1, f);
    W = ih.biWidth; H = ih.biHeight; int row = (W * 3 + 3) & ~3; std::vector<uint8_t> raw(row * H);
    fseek(f, fh.bfOffBits, SEEK_SET); fread(raw.data(), 1, raw.size(), f); fclose(f);
    rgb.resize(W * H * 3);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { const uint8_t* s = &raw[(H - 1 - y) * row + x * 3]; uint8_t* d = &rgb[(y * W + x) * 3]; d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; }
    return true;
}
static ID3D11Texture2D* tex(int W, int H, DXGI_FORMAT f, UINT bind, const void* data, UINT pitch) {
    D3D11_TEXTURE2D_DESC d{(UINT)W, (UINT)H, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0}; D3D11_SUBRESOURCE_DATA s{data, pitch, 0};
    ID3D11Texture2D* t; if (FAILED(dev->CreateTexture2D(&d, data ? &s : nullptr, &t))) { printf("tex fail\n"); exit(1); } return t;
}
static ID3D11ShaderResourceView* srv(ID3D11Texture2D* t) { ID3D11ShaderResourceView* v; dev->CreateShaderResourceView(t, nullptr, &v); return v; }
static ID3D11UnorderedAccessView* uav(ID3D11Texture2D* t) { ID3D11UnorderedAccessView* v; dev->CreateUnorderedAccessView(t, nullptr, &v); return v; }
static ID3D11Buffer* cbuf(const void* d, UINT n) { D3D11_BUFFER_DESC bd{(n + 15) & ~15u, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0}; std::vector<uint8_t> tmp(bd.ByteWidth); memcpy(tmp.data(), d, n); D3D11_SUBRESOURCE_DATA s{tmp.data()}; ID3D11Buffer* b; dev->CreateBuffer(&bd, &s, &b); return b; }
static void save(ID3D11Texture2D* t, int W, int H, const std::wstring& path, bool r8 = false) {
    D3D11_TEXTURE2D_DESC d; t->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st; dev->CreateTexture2D(&d, nullptr, &st); ctx->CopyResource(st, t);
    D3D11_MAPPED_SUBRESOURCE m; ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
    std::vector<uint8_t> rgb(W * H * 3);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        const uint8_t* s = (uint8_t*)m.pData + y * m.RowPitch;
        for (int c = 0; c < 3; c++) rgb[(y * W + x) * 3 + c] = r8 ? s[x] : s[x * 4 + c];
    }
    ctx->Unmap(st, 0);
    FILE* f = _wfopen(path.c_str(), L"wb"); fprintf(f, "P6 %d %d 255\n", W, H); fwrite(rgb.data(), 1, rgb.size(), f); fclose(f);
}

int wmain(int argc, wchar_t** argv) {
    std::wstring ngxDir = argv[1], hlsl = argv[2], dump = argv[3], out = argv[4];
    { std::ifstream f(hlsl); std::stringstream ss; ss << f.rdbuf(); src = ss.str(); }
    // ---- load the dump
    int W, H; std::vector<uint8_t> rgb, srgb;
    readBmp(dump + L"_1_original.bmp", W, H, rgb);
    int sw, sh; readBmp(dump + L"_5_stencil.bmp", sw, sh, srgb);
    std::vector<uint32_t> col(W * H); std::vector<uint8_t> sten(W * H); std::vector<float> dep(W * H);
    for (int i = 0; i < W * H; i++) { col[i] = 0xFF000000u | rgb[i * 3] | (rgb[i * 3 + 1] << 8) | (rgb[i * 3 + 2] << 16); sten[i] = srgb[i * 3]; }
    { FILE* f = _wfopen((dump + L"_6_depth.r32").c_str(), L"rb"); fread(dep.data(), 4, W * H, f); fclose(f); }
    std::map<std::string, std::vector<float>> cam;
    { std::ifstream f(dump + L"_7_cameras.txt"); std::string line; while (std::getline(f, line)) { std::istringstream ls(line); std::string k; ls >> k; float v; while (ls >> v) cam[k].push_back(v); } }
    float *P = cam["P"].data(), *TV = cam["targetW2V_rebased"].data(), *RV = cam["renderedW2V_rebased"].data();
    float pq[3] = {cam["pivotQ"][0], cam["pivotQ"][1], cam["pivotQ"][2]};

    IDXGIFactory1* fac; CreateDXGIFactory1(IID_PPV_ARGS(&fac)); IDXGIAdapter1 *ad, *nv = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; i++) { DXGI_ADAPTER_DESC1 d; ad->GetDesc1(&d); if (d.VendorId == 0x10DE && !nv) nv = ad; }
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    D3D11CreateDevice(nv, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);

    auto hud = tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, col.data(), W * 4);
    auto dpt = tex(W, H, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, dep.data(), W * 4);
    auto stt = tex(W, H, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE, sten.data(), W);
    auto mask = tex(W, H, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
    int bw = (W + 3) / 4, bh = (H + 3) / 4;
    auto bz = tex(bw, bh, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
    auto bl = tex(bw, bh, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
    auto track = tex(4, 1, DXGI_FORMAT_R32_UINT, D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
    auto warped = tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
    auto fixed = tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);

    // ---- player mask, exactly as buildCharacterMask() (stencil mode, pivot-centred seed)
    XMVECTOR q = XMVectorSet(pq[0], pq[1], pq[2], 1);
    XMVECTOR clip = XMVector4Transform(q, XMLoadFloat4x4((XMFLOAT4X4*)P));
    struct { float pu, pv, ru, rv, nearZ, maxZ, sw, sh, useSt, minZ, a, b, grow, p0, p1, p2; } mc;
    mc.pu = XMVectorGetX(clip) / XMVectorGetW(clip) * 0.5f + 0.5f; mc.pv = 0.5f - XMVectorGetY(clip) / XMVectorGetW(clip) * 0.5f;
    if (argc > 5) { mc.pu = (float)_wtof(argv[5]); mc.pv = (float)_wtof(argv[6]); }  // optional tracked centre
    mc.ru = 0.06f; mc.rv = 0.15f; mc.maxZ = 30.f; mc.nearZ = P[14]; mc.sw = (float)W; mc.sh = (float)H; mc.useSt = 1; mc.minZ = 0.25f; mc.a = (float)bw; mc.b = (float)bh; mc.grow = argc > 7 ? (float)_wtof(argv[7]) : 6.f; mc.p0 = mc.p1 = mc.p2 = 0;
    auto mcb = cbuf(&mc, sizeof mc);
    ctx->CSSetConstantBuffers(0, 1, &mcb);
    ID3D11ShaderResourceView* s01[2] = {srv(dpt), srv(stt)}; ctx->CSSetShaderResources(0, 2, s01);
    auto trU = uav(track); UINT zero[4] = {}; ctx->ClearUnorderedAccessViewUint(trU, zero);
    ID3D11UnorderedAccessView* u4[4] = {nullptr, uav(bz), uav(bl), trU}; ctx->CSSetUnorderedAccessViews(0, 4, u4, nullptr);
    ctx->CSSetShader(cs("csSeedNear"), nullptr, 0); ctx->Dispatch((bw + 7) / 8, (bh + 7) / 8, 1);
    ctx->CSSetShader(cs("csBlockInit"), nullptr, 0); ctx->Dispatch((bw + 7) / 8, (bh + 7) / 8, 1);
    auto grow = cs("csBlockGrow"); ctx->CSSetShader(grow, nullptr, 0);
    for (int i = 0; i < 24; i++) ctx->Dispatch((bw + 31) / 32, (bh + 31) / 32, 1);
    ID3D11UnorderedAccessView* n4[4] = {}; ctx->CSSetUnorderedAccessViews(0, 4, n4, nullptr);
    ID3D11ShaderResourceView* s23[2] = {srv(bz), srv(bl)}; ctx->CSSetShaderResources(2, 2, s23);
    ID3D11UnorderedAccessView* t4[4] = {nullptr, nullptr, nullptr, trU}; ctx->CSSetUnorderedAccessViews(0, 4, t4, nullptr);
    ctx->CSSetShader(cs("csBlockStats"), nullptr, 0); ctx->Dispatch((bw + 7) / 8, (bh + 7) / 8, 1);
    ctx->CSSetUnorderedAccessViews(0, 4, n4, nullptr);
    auto mU = uav(mask); ctx->CSSetUnorderedAccessViews(0, 1, &mU, nullptr);
    ctx->CSSetShader(cs("csMask"), nullptr, 0); ctx->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
    ctx->CSSetUnorderedAccessViews(0, 4, n4, nullptr);
    ID3D11ShaderResourceView* n6[9] = {}; ctx->CSSetShaderResources(0, 9, n6);
    {   // report tracking values
        D3D11_TEXTURE2D_DESC d; track->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* st; dev->CreateTexture2D(&d, nullptr, &st); ctx->CopyResource(st, track);
        D3D11_MAPPED_SUBRESOURCE m; ctx->Map(st, 0, D3D11_MAP_READ, 0, &m); uint32_t v[4]; memcpy(v, m.pData, 16); ctx->Unmap(st, 0);
        float zf; memcpy(&zf, &v[0], 4);
        printf("seed centre (%.3f %.3f)  nearest tagged in seed area %.2f m  player blocks %u  centroid (%.3f %.3f)\n", mc.pu, mc.pv, v[0] ? 1000 - zf : -1.f, v[1],
               v[1] ? (v[2] / (float)v[1] * 4 + 2) / W : 0, v[1] ? (v[3] / (float)v[1] * 4 + 2) / H : 0);
    }
    save(mask, W, H, out + L"_mask.ppm", true);

    // ---- NVIDIA Frame Warp, same matrices as the game frame
    const wchar_t* paths[] = {ngxDir.c_str()};
    NVSDK_NGX_FeatureCommonInfo common{}; common.PathListInfo.Path = paths; common.PathListInfo.Length = 1;
    NVSDK_NGX_D3D11_Init(231313132ull, ngxDir.c_str(), dev, &common, NVSDK_NGX_Version_API);
    NVSDK_NGX_Parameter* p; NVSDK_NGX_D3D11_AllocateParameters(&p);
    p->Set("Latewarp.Output.Width", (unsigned)W); p->Set("Latewarp.Output.Height", (unsigned)H);
    NVSDK_NGX_Handle* fh; if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D11_CreateFeature(ctx, NVSDK_NGX_Feature_Reserved15, p, &fh))) { printf("ngx create failed\n"); return 1; }
    p->Set("Latewarp.HudlessColor", (ID3D11Resource*)hud); p->Set("Depth", (ID3D11Resource*)dpt); p->Set("Output", (ID3D11Resource*)warped);
    p->Set("Latewarp.NoWarpMask", (ID3D11Resource*)mask);
    p->Set("Latewarp.WorldToViewMatrix", (void*)TV); p->Set("Latewarp.ViewToClipMatrix", (void*)P);
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", (void*)RV); p->Set("Latewarp.PrevRenderedViewToClipMatrix", (void*)P);
    static float tvX[16], ptX[16];
    if (!GetEnvironmentVariableW(L"REPLAY_GATHER", nullptr, 0)) {
        // fold a 10 degree rotation into the target view and cancel it in the target projection: same warp,
        // but the runtime measures >2 degrees between the views and takes its depth-tested scatter path
        XMMATRIX X = XMMatrixRotationRollPitchYaw(0.f, XMConvertToRadians(10.f), 0.f);
        XMStoreFloat4x4((XMFLOAT4X4*)tvX, XMLoadFloat4x4((XMFLOAT4X4*)TV) * X);
        XMStoreFloat4x4((XMFLOAT4X4*)ptX, XMMatrixInverse(nullptr, X) * XMLoadFloat4x4((XMFLOAT4X4*)P));
        p->Set("Latewarp.WorldToViewMatrix", (void*)tvX); p->Set("Latewarp.ViewToClipMatrix", (void*)ptX);
        printf("forcing scatter path\n");
    }
    if (GetEnvironmentVariableW(L"REPLAY_MATRIXBUFFER", nullptr, 0)) {
        // camera through Latewarp.MatrixBuffer: 128 bytes [M, inverse(M)], M = target clip -> rendered clip.
        // With a matrix buffer the runtime always takes the depth-tested scatter path.
        XMMATRIX Pm = XMLoadFloat4x4((XMFLOAT4X4*)P);
        XMMATRIX vpT = XMLoadFloat4x4((XMFLOAT4X4*)TV) * Pm, vpR = XMLoadFloat4x4((XMFLOAT4X4*)RV) * Pm;
        XMMATRIX M = XMMatrixInverse(nullptr, vpT) * vpR;
        float mb[32]; XMStoreFloat4x4((XMFLOAT4X4*)mb, M); XMStoreFloat4x4((XMFLOAT4X4*)(mb + 16), XMMatrixInverse(nullptr, M));
        D3D11_BUFFER_DESC bd{128, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
        D3D11_SUBRESOURCE_DATA sd0{mb}; ID3D11Buffer* mbuf; dev->CreateBuffer(&bd, &sd0, &mbuf);
        p->Set("Latewarp.MatrixBuffer", (ID3D11Resource*)mbuf);
        printf("using Latewarp.MatrixBuffer\n");
    }
    p->Set("Latewarp.DepthInverted", 1u); p->Set("Latewarp.IsRenderedFrame", 0u);
    printf("evaluate 0x%08X\n", NVSDK_NGX_D3D11_EvaluateFeature(ctx, fh, p, nullptr));
    save(warped, W, H, out + L"_nvidia.ppm");

    // ---- in-paint (no history), as doFrameWarp()
    XMMATRIX Pm = XMLoadFloat4x4((XMFLOAT4X4*)P);
    XMMATRIX VPr = XMLoadFloat4x4((XMFLOAT4X4*)RV) * Pm, VPt = XMLoadFloat4x4((XMFLOAT4X4*)TV) * Pm;
    struct { XMFLOAT4X4 m; float w, h, a, b; XMFLOAT4X4 invVPt, vpHist; float histOn, histDecay, c0, c1; XMFLOAT4X4 vpPrev; float prevOn, p0, p1, p2; } ic{};
    XMStoreFloat4x4(&ic.m, XMMatrixInverse(nullptr, VPr) * VPt); ic.w = (float)W; ic.h = (float)H; ic.a = ic.b = 16;
    XMStoreFloat4x4(&ic.invVPt, XMMatrixInverse(nullptr, VPt)); ic.histOn = 0; ic.histDecay = 0.97f;
    auto icb = cbuf(&ic, sizeof ic); ctx->CSSetConstantBuffers(0, 1, &icb);
    D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = 1e9f;
    ID3D11SamplerState* smp; dev->CreateSamplerState(&sd, &smp); ctx->CSSetSamplers(0, 1, &smp);
    ID3D11ShaderResourceView* is[6] = {srv(warped), srv(hud), srv(dpt), srv(mask), nullptr, srv(stt)}; ctx->CSSetShaderResources(0, 6, is);
    auto fU = uav(fixed); ctx->CSSetUnorderedAccessViews(0, 1, &fU, nullptr);
    ctx->CSSetShader(cs("csInpaint"), nullptr, 0); ctx->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
    ctx->CSSetShaderResources(0, 9, n6); ctx->CSSetUnorderedAccessViews(0, 1, n4, nullptr);
    save(fixed, W, H, out + L"_final.ppm");
    return 0;
}
