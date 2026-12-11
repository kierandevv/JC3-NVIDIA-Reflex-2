// Discovery build: logs how Just Cause 3 renders a frame (render targets, depth, constant-buffer matrices)
// and how it reads the mouse, so the Frame Warp hookup can be wired to real data.
#include "common.h"
#include <MinHook.h>
#include <dinput.h>
#include <unordered_map>
#include <mutex>
#include <cmath>
#include <string>

static FILE* g_log;
static std::mutex g_logMx;
void logf(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_logMx);
    if (!g_log) return;
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}
double nowMs() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c); return double(c.QuadPart) * 1000.0 / double(f.QuadPart);
}

// ---------------------------------------------------------------- state
static ID3D11Device* g_dev;
static ID3D11DeviceContext* g_ctx;
static ID3D11Resource* g_backbuffer;
static uint64_t g_frame;
static bool g_dump;          // dumping the current frame
static int g_drawsInPass;
static double g_lastSec;
static uint64_t g_framesSec;
static std::atomic<int> g_diStateCalls, g_diDataCalls, g_diOtherStateCalls;
static std::atomic<long> g_mouseDx, g_mouseDy;
static std::unordered_map<ID3D11Resource*, void*> g_mapped;

static const char* resName(ID3D11Resource* r, char* buf, size_t n) {
    if (!r) { snprintf(buf, n, "null"); return buf; }
    D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
        snprintf(buf, n, "%p tex %ux%u fmt=%u mips=%u arr=%u ms=%u bind=0x%X%s", (void*)r, d.Width, d.Height, d.Format, d.MipLevels, d.ArraySize,
                 d.SampleDesc.Count, d.BindFlags, r == g_backbuffer ? " [BACKBUFFER]" : "");
    } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d; static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
        snprintf(buf, n, "%p buf %u bind=0x%X usage=%u", (void*)r, d.ByteWidth, d.BindFlags, d.Usage);
    } else snprintf(buf, n, "%p dim=%d", (void*)r, dim);
    return buf;
}

// Looks for 4x4 float matrices that look like a projection or a rigid view matrix, either memory order.
static void scanMatrices(const char* tag, ID3D11Resource* res, const float* f, size_t nfloats) {
    auto fin = [](float v) { return std::isfinite(v) && fabsf(v) < 1e7f; };
    bool any = false;
    for (size_t o = 0; o + 16 <= nfloats; o += 4) {
        const float* m = f + o;
        bool ok = true;
        for (int i = 0; i < 16; i++) ok &= fin(m[i]);
        if (!ok) continue;
        auto at = [&](int r, int c, bool t) { return t ? m[c * 4 + r] : m[r * 4 + c]; };
        for (int t = 0; t < 2; t++) {
            // projection (row-vector): [sx 0 0 0][0 sy 0 0][a b c ±1][0 0 d 0]
            bool proj = at(0, 0, t) > 0.05f && at(1, 1, t) > 0.05f && fabsf(at(0, 1, t)) < 1e-4f && fabsf(at(0, 3, t)) < 1e-4f &&
                        fabsf(at(1, 0, t)) < 1e-4f && fabsf(at(1, 3, t)) < 1e-4f && fabsf(fabsf(at(2, 3, t)) - 1.f) < 1e-3f &&
                        fabsf(at(3, 3, t)) < 1e-4f && fabsf(at(3, 2, t)) > 1e-6f;
            // rigid transform: orthonormal 3x3, last column (0,0,0,1)
            float r0 = at(0, 0, t) * at(0, 0, t) + at(0, 1, t) * at(0, 1, t) + at(0, 2, t) * at(0, 2, t);
            float r1 = at(1, 0, t) * at(1, 0, t) + at(1, 1, t) * at(1, 1, t) + at(1, 2, t) * at(1, 2, t);
            float r2 = at(2, 0, t) * at(2, 0, t) + at(2, 1, t) * at(2, 1, t) + at(2, 2, t) * at(2, 2, t);
            float d01 = at(0, 0, t) * at(1, 0, t) + at(0, 1, t) * at(1, 1, t) + at(0, 2, t) * at(1, 2, t);
            bool rigid = fabsf(r0 - 1) < 1e-3f && fabsf(r1 - 1) < 1e-3f && fabsf(r2 - 1) < 1e-3f && fabsf(d01) < 1e-3f &&
                         fabsf(at(0, 3, t)) < 1e-5f && fabsf(at(1, 3, t)) < 1e-5f && fabsf(at(2, 3, t)) < 1e-5f && fabsf(at(3, 3, t) - 1) < 1e-5f &&
                         (fabsf(at(3, 0, t)) + fabsf(at(3, 1, t)) + fabsf(at(3, 2, t))) > 1e-3f;
            // a generic perspective view-projection: w column non-trivial
            if (proj || rigid) {
                if (!any) { char b[160]; logf("    %s %s", tag, resName(res, b, sizeof b)); any = true; }
                logf("      @%4zu %s %s: %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f", o * 4,
                     proj ? "PROJ" : "RIGID", t ? "T" : "N", m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
            }
        }
    }
    if (any && nfloats <= 256) {
        std::string s;
        char b[32];
        for (size_t i = 0; i < nfloats; i++) { snprintf(b, sizeof b, "%s%.4g", i % 4 ? " " : (i ? " | " : ""), f[i]); s += b; }
        logf("      full: %s", s.c_str());
    }
}

// ---------------------------------------------------------------- context hooks
using PFN_OMSetRT = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using PFN_ClearDSV = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using PFN_ClearRTV = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
using PFN_Draw = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using PFN_DrawIndexed = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using PFN_DrawIndexedInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using PFN_DrawInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using PFN_Map = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using PFN_Unmap = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using PFN_UpdateSub = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
using PFN_SetCB = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
using PFN_CopyRes = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
using PFN_Dispatch = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
static PFN_OMSetRT oOMSetRT; static PFN_ClearDSV oClearDSV; static PFN_ClearRTV oClearRTV; static PFN_Draw oDraw;
static PFN_DrawIndexed oDrawIndexed; static PFN_DrawIndexedInstanced oDrawIndexedInstanced; static PFN_DrawInstanced oDrawInstanced;
static PFN_Map oMap; static PFN_Unmap oUnmap; static PFN_UpdateSub oUpdateSub; static PFN_SetCB oVSSetCB, oPSSetCB;
static PFN_CopyRes oCopyRes; static PFN_Dispatch oDispatch;

static void endPass() {
    if (g_dump && g_drawsInPass) logf("    draws=%d", g_drawsInPass);
    g_drawsInPass = 0;
}
static void STDMETHODCALLTYPE hkOMSetRT(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    if (g_dump) {
        endPass();
        char b[200];
        logf("  OMSetRenderTargets n=%u", n);
        for (UINT i = 0; i < n; i++) {
            ID3D11Resource* r = nullptr;
            if (rtv && rtv[i]) rtv[i]->GetResource(&r);
            logf("    rt%u %s", i, resName(r, b, sizeof b));
            if (r) r->Release();
        }
        if (dsv) {
            ID3D11Resource* r; dsv->GetResource(&r);
            D3D11_DEPTH_STENCIL_VIEW_DESC vd; dsv->GetDesc(&vd);
            logf("    ds  %s viewfmt=%u flags=%u", resName(r, b, sizeof b), vd.Format, vd.Flags);
            r->Release();
        }
    }
    oOMSetRT(c, n, rtv, dsv);
}
static void STDMETHODCALLTYPE hkClearDSV(ID3D11DeviceContext* c, ID3D11DepthStencilView* d, UINT f, FLOAT z, UINT8 s) {
    if (g_dump) { ID3D11Resource* r; d->GetResource(&r); char b[200]; logf("  ClearDSV flags=%u depth=%f stencil=%u %s", f, z, s, resName(r, b, sizeof b)); r->Release(); }
    oClearDSV(c, d, f, z, s);
}
static void STDMETHODCALLTYPE hkClearRTV(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT col[4]) {
    if (g_dump) { ID3D11Resource* r; v->GetResource(&r); char b[200]; logf("  ClearRTV (%g %g %g %g) %s", col[0], col[1], col[2], col[3], resName(r, b, sizeof b)); r->Release(); }
    oClearRTV(c, v, col);
}
static void STDMETHODCALLTYPE hkDraw(ID3D11DeviceContext* c, UINT a, UINT b) { g_drawsInPass++; if (g_dump && g_drawsInPass <= 3) logf("    Draw(%u)", a); oDraw(c, a, b); }
static void STDMETHODCALLTYPE hkDrawIndexed(ID3D11DeviceContext* c, UINT a, UINT b, INT d) { g_drawsInPass++; oDrawIndexed(c, a, b, d); }
static void STDMETHODCALLTYPE hkDrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f) { g_drawsInPass++; oDrawIndexedInstanced(c, a, b, d, e, f); }
static void STDMETHODCALLTYPE hkDrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e) { g_drawsInPass++; oDrawInstanced(c, a, b, d, e); }
static void STDMETHODCALLTYPE hkDispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) { if (g_dump) logf("    Dispatch(%u,%u,%u)", x, y, z); oDispatch(c, x, y, z); }
static HRESULT STDMETHODCALLTYPE hkMap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP t, UINT fl, D3D11_MAPPED_SUBRESOURCE* m) {
    HRESULT hr = oMap(c, r, sub, t, fl, m);
    if (g_dump && SUCCEEDED(hr) && m) g_mapped[r] = m->pData;
    return hr;
}
static void STDMETHODCALLTYPE hkUnmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    if (g_dump) {
        auto it = g_mapped.find(r);
        if (it != g_mapped.end()) {
            D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
                D3D11_BUFFER_DESC d; static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
                if (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) scanMatrices("Map", r, (const float*)it->second, d.ByteWidth / 4);
            }
            g_mapped.erase(it);
        }
    }
    oUnmap(c, r, sub);
}
static void STDMETHODCALLTYPE hkUpdateSub(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* data, UINT rp, UINT dp) {
    if (g_dump && data) {
        D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
            D3D11_BUFFER_DESC d; static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
            if (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) scanMatrices("Update", r, (const float*)data, (box ? box->right - box->left : d.ByteWidth) / 4);
        }
    }
    oUpdateSub(c, r, sub, box, data, rp, dp);
}
static void STDMETHODCALLTYPE hkCopyRes(ID3D11DeviceContext* c, ID3D11Resource* d, ID3D11Resource* s) {
    if (g_dump) { char a[200], b[200]; logf("  CopyResource dst=%s src=%s", resName(d, a, sizeof a), resName(s, b, sizeof b)); }
    oCopyRes(c, d, s);
}

// ---------------------------------------------------------------- present
using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
static PFN_Present oPresent;
static HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!g_backbuffer) sc->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&g_backbuffer), g_backbuffer ? g_backbuffer->Release() : 0;
    if (g_dump) { endPass(); logf("  Present sync=%u flags=0x%X  ===== end of frame %llu", sync, flags, g_frame); }
    HRESULT hr = oPresent(sc, sync, flags);
    g_frame++;
    g_framesSec++;
    double t = nowMs();
    if (t - g_lastSec >= 1000.0) {
        logf("[sec] frame=%llu fps=%.1f diState=%d diData=%d diOtherState=%d mouse dx=%ld dy=%ld", g_frame, g_framesSec * 1000.0 / (t - g_lastSec),
             g_diStateCalls.exchange(0), g_diDataCalls.exchange(0), g_diOtherStateCalls.exchange(0), g_mouseDx.exchange(0), g_mouseDy.exchange(0));
        g_lastSec = t; g_framesSec = 0;
    }
    static bool f9;
    bool k = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    bool trig = (k && !f9) || g_frame == 2000 || g_frame == 5000;
    f9 = k;
    g_dump = trig;
    g_drawsInPass = 0;
    if (g_dump) {
        DXGI_SWAP_CHAIN_DESC d; sc->GetDesc(&d);
        char b[200];
        logf("===== DUMP frame %llu  swapchain %ux%u fmt=%u buffers=%u windowed=%d swapeffect=%u  bb=%s", g_frame, d.BufferDesc.Width, d.BufferDesc.Height,
             d.BufferDesc.Format, d.BufferCount, d.Windowed, d.SwapEffect, resName(g_backbuffer, b, sizeof b));
    }
    return hr;
}
using PFN_ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
static PFN_ResizeBuffers oResizeBuffers;
static HRESULT STDMETHODCALLTYPE hkResizeBuffers(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    g_backbuffer = nullptr;
    logf("ResizeBuffers %u %ux%u fmt=%u", n, w, h, f);
    return oResizeBuffers(sc, n, w, h, f, fl);
}

static void hookSwapChain(IDXGISwapChain* sc) {
    static bool done;
    if (done) return;
    done = true;
    MH_CreateHook(vfn(sc, 8), (void*)hkPresent, (void**)&oPresent);
    MH_CreateHook(vfn(sc, 13), (void*)hkResizeBuffers, (void**)&oResizeBuffers);
    MH_EnableHook(MH_ALL_HOOKS);
    logf("swapchain hooked");
}
using PFN_CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
static PFN_CreateSwapChain oCreateSwapChain;
static HRESULT STDMETHODCALLTYPE hkCreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
    logf("CreateSwapChain %ux%u fmt=%u count=%u windowed=%d effect=%u flags=0x%X", d->BufferDesc.Width, d->BufferDesc.Height, d->BufferDesc.Format,
         d->BufferCount, d->Windowed, d->SwapEffect, d->Flags);
    HRESULT hr = oCreateSwapChain(f, dev, d, out);
    if (SUCCEEDED(hr)) hookSwapChain(*out);
    return hr;
}

static void hookContext(ID3D11DeviceContext* c) {
    MH_CreateHook(vfn(c, 33), (void*)hkOMSetRT, (void**)&oOMSetRT);
    MH_CreateHook(vfn(c, 53), (void*)hkClearDSV, (void**)&oClearDSV);
    MH_CreateHook(vfn(c, 50), (void*)hkClearRTV, (void**)&oClearRTV);
    MH_CreateHook(vfn(c, 13), (void*)hkDraw, (void**)&oDraw);
    MH_CreateHook(vfn(c, 12), (void*)hkDrawIndexed, (void**)&oDrawIndexed);
    MH_CreateHook(vfn(c, 20), (void*)hkDrawIndexedInstanced, (void**)&oDrawIndexedInstanced);
    MH_CreateHook(vfn(c, 21), (void*)hkDrawInstanced, (void**)&oDrawInstanced);
    MH_CreateHook(vfn(c, 14), (void*)hkMap, (void**)&oMap);
    MH_CreateHook(vfn(c, 15), (void*)hkUnmap, (void**)&oUnmap);
    MH_CreateHook(vfn(c, 48), (void*)hkUpdateSub, (void**)&oUpdateSub);
    MH_CreateHook(vfn(c, 47), (void*)hkCopyRes, (void**)&oCopyRes);
    MH_CreateHook(vfn(c, 41), (void*)hkDispatch, (void**)&oDispatch);
    MH_EnableHook(MH_ALL_HOOKS);
}

using PFN_D3D11CreateDevice = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**,
                                               D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
static PFN_D3D11CreateDevice oD3D11CreateDevice;
static HRESULT WINAPI hkD3D11CreateDevice(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE s, UINT fl, const D3D_FEATURE_LEVEL* fls, UINT n, UINT sdk,
                                          ID3D11Device** dev, D3D_FEATURE_LEVEL* lvl, ID3D11DeviceContext** ctx) {
    HRESULT hr = oD3D11CreateDevice(a, t, s, fl, fls, n, sdk, dev, lvl, ctx);
    logf("D3D11CreateDevice flags=0x%X hr=0x%08X", fl, hr);
    if (SUCCEEDED(hr) && dev && *dev && !g_dev) {
        g_dev = *dev;
        (*dev)->GetImmediateContext(&g_ctx);
        g_ctx->Release();
        hookContext(g_ctx);
        IDXGIDevice* dx; IDXGIAdapter* ad; IDXGIFactory* f;
        if (SUCCEEDED(g_dev->QueryInterface(IID_PPV_ARGS(&dx)))) {
            dx->GetAdapter(&ad);
            DXGI_ADAPTER_DESC ds; ad->GetDesc(&ds);
            logf("adapter: %ls", ds.Description);
            ad->GetParent(IID_PPV_ARGS(&f));
            MH_CreateHook(vfn(f, 10), (void*)hkCreateSwapChain, (void**)&oCreateSwapChain);
            MH_EnableHook(MH_ALL_HOOKS);
            f->Release(); ad->Release(); dx->Release();
        }
        logf("device hooked");
    }
    return hr;
}

// ---------------------------------------------------------------- DirectInput
using PFN_GetDeviceState = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPVOID);
using PFN_GetDeviceData = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
static PFN_GetDeviceState oGetDeviceState; static PFN_GetDeviceData oGetDeviceData;
static std::unordered_map<void*, bool> g_isMouse;
static HRESULT STDMETHODCALLTYPE hkGetDeviceState(IDirectInputDevice8W* d, DWORD cb, LPVOID p) {
    HRESULT hr = oGetDeviceState(d, cb, p);
    if (g_isMouse.count(d) && g_isMouse[d]) {
        g_diStateCalls++;
        if (SUCCEEDED(hr) && cb >= 8) { g_mouseDx += ((LONG*)p)[0]; g_mouseDy += ((LONG*)p)[1]; }
        static int logged; if (logged++ < 3) logf("mouse GetDeviceState cb=%u hr=0x%08X thread=%u", cb, hr, GetCurrentThreadId());
    } else g_diOtherStateCalls++;
    return hr;
}
static HRESULT STDMETHODCALLTYPE hkGetDeviceData(IDirectInputDevice8W* d, DWORD cb, LPDIDEVICEOBJECTDATA od, LPDWORD n, DWORD fl) {
    HRESULT hr = oGetDeviceData(d, cb, od, n, fl);
    if (g_isMouse.count(d) && g_isMouse[d]) {
        g_diDataCalls++;
        if (SUCCEEDED(hr) && od && n)
            for (DWORD i = 0; i < *n; i++) {
                auto* e = (DIDEVICEOBJECTDATA*)((BYTE*)od + i * cb);
                if (e->dwOfs == DIMOFS_X) g_mouseDx += (LONG)e->dwData;
                if (e->dwOfs == DIMOFS_Y) g_mouseDy += (LONG)e->dwData;
            }
        static int logged; if (logged++ < 3) logf("mouse GetDeviceData cb=%u n=%u flags=%u hr=0x%08X thread=%u", cb, n ? *n : 0, fl, hr, GetCurrentThreadId());
    }
    return hr;
}
using PFN_DICreateDevice = HRESULT(STDMETHODCALLTYPE*)(IDirectInput8W*, REFGUID, LPDIRECTINPUTDEVICE8W*, LPUNKNOWN);
static PFN_DICreateDevice oDICreateDevice;
static HRESULT STDMETHODCALLTYPE hkDICreateDevice(IDirectInput8W* di, REFGUID g, LPDIRECTINPUTDEVICE8W* out, LPUNKNOWN u) {
    HRESULT hr = oDICreateDevice(di, g, out, u);
    if (SUCCEEDED(hr)) {
        bool mouse = IsEqualGUID(g, GUID_SysMouse) != 0;
        g_isMouse[*out] = mouse;
        logf("DInput CreateDevice mouse=%d kbd=%d dev=%p", mouse, IsEqualGUID(g, GUID_SysKeyboard), (void*)*out);
        static bool hooked;
        if (!hooked) {
            hooked = true;
            MH_CreateHook(vfn(*out, 9), (void*)hkGetDeviceState, (void**)&oGetDeviceState);
            MH_CreateHook(vfn(*out, 10), (void*)hkGetDeviceData, (void**)&oGetDeviceData);
            MH_EnableHook(MH_ALL_HOOKS);
        }
    }
    return hr;
}
using PFN_DirectInput8Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
static PFN_DirectInput8Create oDirectInput8Create;
static HRESULT WINAPI hkDirectInput8Create(HINSTANCE h, DWORD v, REFIID r, LPVOID* o, LPUNKNOWN u) {
    HRESULT hr = oDirectInput8Create(h, v, r, o, u);
    logf("DirectInput8Create hr=0x%08X wide=%d", hr, IsEqualIID(r, IID_IDirectInput8W));
    static bool hooked;
    if (SUCCEEDED(hr) && !hooked) {
        hooked = true;
        MH_CreateHook(vfn((IUnknown*)*o, 3), (void*)hkDICreateDevice, (void**)&oDICreateDevice);
        MH_EnableHook(MH_ALL_HOOKS);
    }
    return hr;
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        wchar_t path[MAX_PATH]; GetModuleFileNameW(h, path, MAX_PATH);
        std::wstring p(path); p = p.substr(0, p.find_last_of(L"\\/") + 1) + L"JC3Reflex2_probe.log";
        g_log = _wfopen(p.c_str(), L"w");
        g_lastSec = nowMs();
        logf("probe loaded");
        MH_Initialize();
        LoadLibraryW(L"d3d11.dll");
        LoadLibraryW(L"dinput8.dll");
        MH_CreateHookApi(L"d3d11", "D3D11CreateDevice", (void*)hkD3D11CreateDevice, (void**)&oD3D11CreateDevice);
        MH_CreateHookApi(L"dinput8", "DirectInput8Create", (void*)hkDirectInput8Create, (void**)&oDirectInput8Create);
        MH_EnableHook(MH_ALL_HOOKS);
    }
    return TRUE;
}
