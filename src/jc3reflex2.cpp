// JC3Reflex2.asi - NVIDIA Reflex 2 (Frame Warp + Reflex Low Latency) for Just Cause 3.
//
// How it works (see README.md):
//  * Hooks the game's D3D11 immediate context, swap chain and DirectInput mouse.
//  * Each frame it captures the game's camera (256-byte constant buffer: projection, world->view, view->world),
//    the scene colour right after SMAA (before any UI) and the scene depth (converted to R32F).
//  * At Present it reads the mouse movement the game has not consumed yet (the game polls only at 30 Hz),
//    turns it into a third-person orbit around the player (pivot solved from the camera's own motion),
//    and has nvngx_latewarp.dll (NGX feature 15, D3D11 path) reproject the frame to that newer camera.
//  * Reflex Low Latency through NVAPI sleep mode + latency markers, and an ImGui overlay with FPS and latency.
#include "common.h"
#include <MinHook.h>
#include <dinput.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <nvsdk_ngx.h>
#include <nvapi.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <mutex>
#include <string>
#include <cmath>
#include <deque>
#include <algorithm>
#include <vector>
using namespace DirectX;

// ============================================================ logging / time
static FILE* g_log;
static std::mutex g_logMx;
void logf(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_logMx);
    if (!g_log) return;
    SYSTEMTIME st; GetLocalTime(&st);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}
double nowMs() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c); return double(c.QuadPart) * 1000.0 / double(f.QuadPart);
}

// ============================================================ settings (JC3Reflex2.ini)
static std::wstring g_dir, g_ini;
static void discoveryCameraStack();
static float g_extraLeadMs = 8.f;  // self-tuned look-ahead lead beyond one poll interval (ms)
struct Settings {
    int keyWarp = VK_F8, keyOverlay = VK_F7, keyReflex = VK_F6, keyDetails = VK_F5, keyTelemetry = VK_F10, keyFpsCap = VK_F9;
    int fpsCap = 0;  // 0 = uncapped, else 30/60/120/240
    bool warp = true, overlay = true, details = false;
    int reflexMode = 1;  // 0 off, 1 on, 2 on + boost
    float yawPerCount = 0, pitchPerCount = 0;  // radians per mouse count, learnt automatically (0 = not yet)
    int calibrated = 0;
    float pivotDistance = 0;                   // 0 = automatic
    float maxWarpDeg = 25;
    float strength = 1.0f;
    float lookAhead = 1.0f;  // 0 = off, 1 = predict one full poll interval
    bool lookAheadAuto = false;  // old self-tuning lead (superseded by the fitted predictor)
    float lookAheadMs = 38.f;    // prediction lead (input-level look-ahead)
    bool drawAhead = true;       // turn the renderer's copy of the camera instead of feeding the game predicted counts
    float drawAheadMaxDeg = 12.f;
    float drawAheadVelocity = 0.f;  // share of hand speed x (hand-over -> present) added on top; measured to overshoot
    bool drawAheadDebug = false;
    float accelWeight = 0.75f;   // acceleration term in the prediction
    int keyLookAhead = VK_F3;
    bool characterMask = true;
    int keyStrength = VK_F11;
    bool blockKeysFromGame = false;
    bool inpaint = true;
    bool edgeBand = true;
    bool discovery = false;
    bool historyFill = true;
    bool stencilMask = true;
    float smoothMs = 12.f;  // mouse sample line-fit window (0 = raw)
    float maskGrowPx = 6.f;
    bool displayWarp = true;
    bool forceScatter = true;
    bool holdOnStop = true;   // always use the runtime's depth-tested scatter path   // with an FPS cap below the display rate, re-warp and present between game frames
    int displayHz = 0;         // 0 = monitor refresh rate  // grow the player mask over his soft (anti-aliased / motion-blurred) edge
    float leadBiasMs = 4.f;  // keep the rendered camera this far ahead of the hand (ms of motion)
    int keyInpaint = VK_F4;
    float overlayScale = 1.4f;
} S;
static float iniF(const wchar_t* k, float d) { wchar_t b[64]; GetPrivateProfileStringW(L"JC3Reflex2", k, L"", b, 64, g_ini.c_str()); return b[0] ? (float)_wtof(b) : d; }
static int iniI(const wchar_t* k, int d) { return GetPrivateProfileIntW(L"JC3Reflex2", k, d, g_ini.c_str()); }
static void iniW(const wchar_t* k, double v, bool isInt = false) {
    wchar_t b[64]; if (isInt) swprintf(b, 64, L"%d", (int)v); else swprintf(b, 64, L"%.9g", v);
    WritePrivateProfileStringW(L"JC3Reflex2", k, b, g_ini.c_str());
}
static void loadSettings() {
    if (GetFileAttributesW(g_ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const char* txt =
            "; JC3Reflex2 settings. Keys are Windows virtual-key codes (F5=116, F6=117, F7=118, F8=119, F9=120, F10=121).\r\n"
            "[JC3Reflex2]\r\nFrameWarp=1\r\nReflexMode=1\r\nOverlay=1\r\nDetails=0\r\n"
            "KeyFrameWarp=119\r\nKeyOverlay=118\r\nKeyReflex=117\r\nKeyDetails=116\r\nKeyTelemetry=121\r\nKeyFpsCap=120\r\n"
            "; 0 = uncapped, or 30 / 60 / 120 / 240 (F9 cycles)\r\nFpsCap=0\r\n"
            "; 0 = learn the third-person orbit pivot automatically, otherwise metres from camera to pivot\r\nPivotDistance=0\r\n"
            "; Frame Warp strength 0..1 (F11 cycles 100/75/50/25%), smooth limit on the warp angle, player no-warp mask\r\n"
            "Strength=1\r\nMaxWarpDegrees=25\r\nCharacterMask=1\r\nKeyStrength=122\r\n"
            "; look-ahead (predictive rendering): 0 off, 1 = predict one 30 Hz poll ahead (F3 toggles)\r\nLookAhead=1\r\nKeyLookAhead=114\r\n"
            "; 1 = the game (and mods' key bindings) never see the hotkeys above\r\nHideHotkeysFromGame=1\r\n"
            "; fill holes the warp uncovers with background instead of a duplicate of the object (F4 toggles)\r\nInpaint=1\r\nKeyInpaint=115\r\nOverlayScale=1.4\r\n"
            "; learnt automatically while you play; delete these lines to re-learn\r\nYawPerCount=0\r\nPitchPerCount=0\r\nCalibrated=0\r\n";
        FILE* f = _wfopen(g_ini.c_str(), L"wb"); if (f) { fputs(txt, f); fclose(f); }
    }
    S.warp = iniI(L"FrameWarp", 1) != 0; S.reflexMode = iniI(L"ReflexMode", 1); S.overlay = iniI(L"Overlay", 1) != 0; S.details = iniI(L"Details", 0) != 0;
    S.keyWarp = iniI(L"KeyFrameWarp", VK_F8); S.keyOverlay = iniI(L"KeyOverlay", VK_F7); S.keyReflex = iniI(L"KeyReflex", VK_F6);
    S.keyDetails = iniI(L"KeyDetails", VK_F5); S.keyTelemetry = iniI(L"KeyTelemetry", VK_F10);
    S.keyFpsCap = iniI(L"KeyFpsCap", VK_F9); S.fpsCap = iniI(L"FpsCap", 0);
    S.pivotDistance = iniF(L"PivotDistance", 0); S.maxWarpDeg = iniF(L"MaxWarpDegrees", 25); S.strength = std::clamp(iniF(L"Strength", 1.f), 0.f, 1.f);
    S.characterMask = iniI(L"CharacterMask", 1) != 0; S.lookAhead = std::clamp(iniF(L"LookAhead", 1.f), 0.f, 1.5f); S.lookAheadAuto = iniI(L"LookAheadAuto", 0) != 0; S.lookAheadMs = std::clamp(iniF(L"LookAheadMs", 38.f), 0.f, 80.f); S.accelWeight = std::clamp(iniF(L"LookAheadAccel", 0.75f), 0.f, 2.f); S.drawAhead = iniI(L"DrawAhead", 1) != 0; S.drawAheadDebug = iniI(L"DrawAheadDebug", 0) != 0; S.drawAheadMaxDeg = std::clamp(iniF(L"DrawAheadMaxDegrees", 12.f), 1.f, 30.f); S.drawAheadVelocity = std::clamp(iniF(L"DrawAheadVelocity", 0.f), 0.f, 1.5f); g_extraLeadMs = std::clamp(iniF(L"LookAheadExtraMs", 8.f), 0.f, 15.f); S.keyLookAhead = iniI(L"KeyLookAhead", VK_F3); S.blockKeysFromGame = iniI(L"HideHotkeysFromGame", 0) != 0; S.inpaint = iniI(L"Inpaint", 1) != 0; S.edgeBand = iniI(L"EdgeBand", 1) != 0; S.discovery = iniI(L"Discovery", 0) != 0; S.historyFill = iniI(L"HistoryFill", 1) != 0; S.stencilMask = iniI(L"StencilMask", 1) != 0; S.smoothMs = std::clamp(iniF(L"MouseSmoothMs", 12.f), 0.f, 40.f); S.maskGrowPx = std::clamp(iniF(L"MaskGrowPx", 6.f), 0.f, 16.f); S.displayWarp = iniI(L"DisplayRateWarp", 1) != 0; S.forceScatter = iniI(L"ForceScatterPath", 1) != 0; S.holdOnStop = iniI(L"HoldOnStop", 1) != 0; S.displayHz = iniI(L"DisplayHz", 0); S.leadBiasMs = std::clamp(iniF(L"LeadBiasMs", 4.f), -10.f, 10.f); S.keyInpaint = iniI(L"KeyInpaint", VK_F4); S.keyStrength = iniI(L"KeyStrength", VK_F11); S.overlayScale = iniF(L"OverlayScale", 1.4f);
    S.yawPerCount = iniF(L"YawPerCount", 0); S.pitchPerCount = iniF(L"PitchPerCount", 0); S.calibrated = iniI(L"Calibrated", 0);
    // (measured on every recording: about -0.0013 rad per count on both axes; a saved value far from that is a bad
    // calibration, and the default is safer)
    if (!(fabsf(S.yawPerCount) > 3e-4f && fabsf(S.yawPerCount) < 6e-3f)) { S.yawPerCount = -0.0013f; S.calibrated = 1; }
    if (!(fabsf(S.pitchPerCount) > 3e-4f && fabsf(S.pitchPerCount) < 6e-3f)) { S.pitchPerCount = -0.0013f; S.calibrated = 1; }
}
static void saveToggles() {
    iniW(L"FrameWarp", S.warp, true); iniW(L"ReflexMode", S.reflexMode, true); iniW(L"Overlay", S.overlay, true); iniW(L"Details", S.details, true); iniW(L"FpsCap", S.fpsCap, true); iniW(L"Strength", S.strength); iniW(L"CharacterMask", S.characterMask, true); iniW(L"LookAhead", S.lookAhead); iniW(L"Inpaint", S.inpaint, true);
}

// ============================================================ global state
static ID3D11Device* g_dev;
static ID3D11Device1* g_dev1;
static ID3D11DeviceContext* g_ctx;
static ID3D11DeviceContext1* g_ctx1;
static ID3DDeviceContextState* g_myState;
static IDXGISwapChain* g_sc;
static ID3D11Texture2D* g_bb;
static UINT g_w, g_h;
static uint64_t g_frame;

// per-frame capture
static bool g_haveCam, g_captured, g_bbBound;
static int g_drawsSinceBind, g_uiDraws;
static ID3D11Resource* g_prevRT0;
static ID3D11Resource* g_depthRes;     // scene depth, discovered each frame (bound with the backbuffer after SMAA)
static float g_camP[16], g_camV[16], g_camVi[16];
// With draw-ahead the frame is drawn from the game's camera turned a little further. g_camV/g_camVi are what was
// drawn; g_camVG/g_camViG are the game's own camera of that frame (the turn taken back off), which is what the
// mouse model, calibration and pivot learning must follow.
static float g_camVG[16], g_camViG[16]; static float g_daFrameYaw, g_daFramePitch;
static ID3D11Buffer* g_camCB;
struct MapRec { ID3D11Resource* r; void* p; };
static MapRec g_maps[8]; static int g_nMaps;

// our resources
static ID3D11Texture2D *g_hudless, *g_depthF, *g_warped, *g_final;
static ID3D11ShaderResourceView *g_hudlessSRV, *g_warpedSRV, *g_bbSRV;
static ID3D11UnorderedAccessView *g_depthUAV, *g_finalUAV;
static ID3D11RenderTargetView* g_bbRTV;
static ID3D11ComputeShader *g_csDepth, *g_csComposite, *g_csMask;
static ID3D11Texture2D *g_mask, *g_fixed; static ID3D11UnorderedAccessView *g_maskUAV, *g_fixedUAV; static ID3D11ShaderResourceView *g_maskSRV, *g_fixedSRV, *g_depthFSRV2;
static ID3D11ComputeShader* g_csInpaint; static ID3D11ComputeShader* g_csStencil; static ID3D11ShaderResourceView* g_stencilSRV; static ID3D11Texture2D* g_stencilTex; static ID3D11UnorderedAccessView* g_stencilUAV; static ID3D11ShaderResourceView* g_stencilTexSRV; static bool g_maskFromStencil;
static ID3D11Texture2D* g_history; static ID3D11ShaderResourceView* g_historySRV; static XMFLOAT4X4 g_histVP; static XMFLOAT3 g_histPos; static bool g_histValid, g_histUsedThisFrame; static double g_histT; static ID3D11SamplerState* g_linSampler; static ID3D11Buffer* g_inpCB; static bool g_inpaintedThisFrame;
static ID3D11UnorderedAccessView* g_unusedUAV; static ID3D11ShaderResourceView* g_depthFSRV; static ID3D11Buffer* g_maskCB;
static bool g_maskUsed;
// Previous RENDERED game frame (colour, depth, stencil + its camera), two alternating sets: the in-paint pass reads the
// active one (frame N-1) during frame N and its extra presents, while frame N is copied into the other set.
struct PrevSet { ID3D11Texture2D *hud, *dep, *sten; ID3D11ShaderResourceView *hudS, *depS, *stenS; XMFLOAT4X4 vp; XMFLOAT3 pos; bool valid; double t; };
static PrevSet g_prev[2]; static int g_prevActive, g_prevPending = -1;
static int g_seqLeft; static ID3D11Texture2D* g_seqFull; static ID3D11ShaderResourceView* g_seqFullSRV; static ID3D11ComputeShader* g_csDown; static ID3D11Texture2D* g_seqSmall; static ID3D11UnorderedAccessView* g_seqSmallUAV;
static ID3D11Texture2D* g_uiSrc; static ID3D11ShaderResourceView* g_uiSrcSRV;   // frame image with UI (for display-rate warps)
// Measured distance to the player (nearest depth of his seeded body), read back without stalling via a staging ring.
static ID3D11Texture2D* g_seedZ; static ID3D11UnorderedAccessView* g_seedZUAV; static ID3D11Texture2D* g_seedStage[3]; static int g_seedFrame;
static float g_playerDist; static double g_playerDistT; static float g_trackU, g_trackV; static double g_trackT;
static ID3D11ComputeShader *g_csSeedNear, *g_csBlockStats;
static ID3D11ComputeShader *g_csBlockInit, *g_csBlockGrow; static ID3D11Texture2D *g_blockZ, *g_blockL;
static ID3D11UnorderedAccessView *g_blockZUAV, *g_blockLUAV; static ID3D11ShaderResourceView *g_blockZSRV, *g_blockLSRV;
static ID3D11ShaderResourceView* g_depthSRV; static ID3D11Resource* g_depthSRVRes;

// NGX
static NVSDK_NGX_Parameter* g_ngxParams;
static NVSDK_NGX_Handle* g_ngxFeature;
static bool g_ngxReady; static std::string g_ngxStatus = "not initialised";
static UINT g_ngxW, g_ngxH;
static const unsigned long long kAppId = 231313132ull;

// mouse
using PFN_GetDeviceState = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8A*, DWORD, LPVOID);
static PFN_GetDeviceState oGetDeviceState;
static IDirectInputDevice8A* g_mouse; static IDirectInputDevice8A* g_keyboard; static IDirectInputDevice8A* g_probeDev;
static bool g_reshadeHost;  // loaded by ReShade: it owns device creation, the swap chain and Present
static std::mutex g_mouseMx;
static long g_stashZ;                             // wheel counts we read early and still owe the game
static long g_pendX, g_pendY;                     // counts the mouse produced that the game has not been given
static long long g_consumedX, g_consumedY;        // cumulative counts handed to the game
static long g_batchX, g_batchY; static unsigned g_batchSeq;
// recent polls (time, counts handed to the game): the model of the game's camera used by the calibration
static struct { double t; long bx, by; } g_polls[32]; static int g_pollHead, g_pollCount;  // counts the game consumed at its latest poll
static double g_lastGamePoll, g_pollRateHz; static int g_pollsThisSec; static double g_pollSecStart;
static thread_local bool t_ourRead;

// calibration / pivot
static double g_calSxyY, g_calSxxY, g_calSxyP, g_calSxxP; static int g_calN;
static double g_winT0; static float g_winYaw0, g_winPitch0; static long long g_winCx0, g_winCy0; static bool g_winValid;
static float g_prevYaw, g_prevPitch;
static XMFLOAT3 g_pivotQ = {-0.55f, 0.3f, -3.8f};  // pivot in view space (right-handed, camera looks down -z)
static double g_pvA[9], g_pvB[3]; static int g_pvN; static bool g_prevCamValid; static float g_prevVi[16];

// stats
static double g_lastPresent, g_fpsAccumT; static int g_fpsFrames; static float g_fps, g_frameMs;
static std::deque<float> g_ftHist;
static float g_latRender, g_latGpuTail, g_camAgeGame, g_camAgeWarp; static double g_lastLatQuery;
static double g_presentCallT;
static float g_lastWarpYawDeg, g_lastWarpPitchDeg; static bool g_warpedThisFrame; static int g_warpFails;
static bool g_nvapi; static int g_reflexApplied = -1; static uint64_t g_nvFrame = 1;
static FILE* g_tele; static double g_teleEnd;
static bool g_imgui;

// ============================================================ helpers
template <class T> static void rel(T*& p) { if (p) { p->Release(); p = nullptr; } }
static void releaseSized() {
    rel(g_hudless); rel(g_depthF); rel(g_warped); rel(g_final); rel(g_hudlessSRV); rel(g_warpedSRV); rel(g_bbSRV);
    rel(g_depthUAV); rel(g_finalUAV); rel(g_bbRTV); rel(g_depthSRV); g_depthSRVRes = nullptr; rel(g_mask); rel(g_maskUAV); rel(g_depthFSRV); rel(g_fixed); rel(g_fixedUAV); rel(g_maskSRV); rel(g_fixedSRV); rel(g_history); rel(g_historySRV); g_histValid = false;
    for (auto& ps : g_prev) { rel(ps.hud); rel(ps.dep); rel(ps.sten); rel(ps.hudS); rel(ps.depS); rel(ps.stenS); ps.valid = false; } g_prevPending = -1; rel(g_seqSmall); rel(g_seqSmallUAV); rel(g_seqFull); rel(g_seqFullSRV); rel(g_uiSrc); rel(g_uiSrcSRV); rel(g_stencilTex); rel(g_stencilUAV); rel(g_stencilSRV); rel(g_stencilTexSRV);
    rel(g_blockZ); rel(g_blockL); rel(g_blockZUAV); rel(g_blockLUAV); rel(g_blockZSRV); rel(g_blockLSRV);
    rel(g_seedZ); rel(g_seedZUAV); for (auto& t : g_seedStage) rel(t); g_seedFrame = 0;
    if (g_ngxFeature) { NVSDK_NGX_D3D11_ReleaseFeature(g_ngxFeature); g_ngxFeature = nullptr; }
    g_w = g_h = 0;
}
static bool keyPressed(int vk) {
    static bool down[256];
    bool d = (GetAsyncKeyState(vk) & 0x8000) != 0;
    bool p = d && !down[vk & 255];
    down[vk & 255] = d;
    return p;
}
static void marker(NV_LATENCY_MARKER_TYPE t, uint64_t frame) {
    if (!g_nvapi) return;
    NV_LATENCY_MARKER_PARAMS p{}; p.version = NV_LATENCY_MARKER_PARAMS_VER1; p.frameID = frame; p.markerType = t;
    NvAPI_D3D_SetLatencyMarker(g_dev, &p);
}

static const char* kShaders = R"(
Texture2D<float> gDepth : register(t0);
RWTexture2D<float> gDepthOut : register(u0);
[numthreads(8,8,1)] void csDepth(uint3 id : SV_DispatchThreadID) { gDepthOut[id.xy] = gDepth[id.xy]; }

// Stencil plane of the scene depth buffer (investigation: does the game tag the player character in stencil?)
Texture2D<uint2> gDS : register(t0);
RWTexture2D<float> gStencilOut : register(u0);
[numthreads(8,8,1)] void csStencil(uint3 id : SV_DispatchThreadID) { gStencilOut[id.xy] = gDS[id.xy].y / 255.0; }

// 4x box downscale of the backbuffer (sequence capture: what was actually presented, frame by frame)
Texture2D<float4> gSeqSrc : register(t0);
RWTexture2D<float4> gSeqDst : register(u0);
[numthreads(8,8,1)] void csDown(uint3 id : SV_DispatchThreadID) {
    float4 a = 0;
    [unroll] for (int y = 0; y < 4; y++) [unroll] for (int x = 0; x < 4; x++) a += gSeqSrc[id.xy * 4 + int2(x, y)];
    gSeqDst[id.xy] = a / 16;
}

Texture2D<float4> gFinal : register(t0);     // backbuffer with UI
Texture2D<float4> gHudless : register(t1);   // scene before UI
Texture2D<float4> gWarped : register(t2);    // warped scene
RWTexture2D<float4> gOut : register(u0);
[numthreads(8,8,1)] void csComposite(uint3 id : SV_DispatchThreadID) {
    float4 f = gFinal[id.xy], h = gHudless[id.xy];
    float d = max(max(abs(f.r - h.r), abs(f.g - h.g)), abs(f.b - h.b));
    gOut[id.xy] = d > (1.5 / 255.0) ? f : gWarped[id.xy];   // keep UI pixels as drawn, warp the rest
}

// No-warp mask for the player character. JC3 tags movable objects in the stencil buffer (bit 0x10: Rico's skin 0x52,
// clothes 0x72, his gear, parachute, grapple and vehicles 0x12). The player is every tagged pixel CONNECTED to the
// part of him at the orbit pivot without a jump in depth: that takes in the canopy through its lines and anything
// he holds or rides, but not a parked car behind him (depth jump). The connected fill runs on 4x4 blocks (keeping
// 1-pixel lines: a block is tagged if any of its pixels is) and is refined back to full resolution.
// Without stencil it falls back to "near the pivot depth inside an ellipse".
cbuffer MaskParams : register(b0) { float2 gPivotUV; float2 gRadiusUV; float gNear; float gMaxZ; float2 gSize; float gUseStencil; float gMinZ; float2 gBlocks; float gGrowPx; float3 gMaskPad3; };
Texture2D<float> gDepthF : register(t0);
Texture2D<float> gSten : register(t1);
Texture2D<float> gBZr : register(t2);      // block depth (nearest tagged pixel), 0 = no tagged pixel
Texture2D<float> gBLr : register(t3);      // block label (1 = part of the player)
RWTexture2D<float> gMask : register(u0);
RWTexture2D<float> gBZ : register(u1);
RWTexture2D<float> gBL : register(u2);
// u3 "track" (4 x uint): [0] asuint(1000 - nearest seed depth) via InterlockedMax (cleared to 0),
// [1] player block count, [2] sum of block x, [3] sum of block y (centroid, for tracking the seed next frame)
RWTexture2D<uint> gTrack : register(u3);
float viewZ(int2 q) { float d = gDepthF[clamp(q, int2(0, 0), int2(gSize) - 1)]; return d > 0 ? gNear / d : 1e9; }
bool tagged(int2 q) { q = clamp(q, int2(0, 0), int2(gSize) - 1); return (((uint)round(gSten[q] * 255)) & 0x10) != 0; }
bool zClose(float a, float b) { return abs(a - b) < max(0.35, 0.12 * min(a, b)); }
// growth between neighbouring blocks: lines rising to the canopy get steadily further away
bool zGrow(float a, float b) { return abs(a - b) < max(0.5, 0.18 * min(a, b)); }

float blockZmin(uint2 b) {
    float zmin = 1e9;
    [unroll] for (int y = 0; y < 4; y++) [unroll] for (int x = 0; x < 4; x++) {
        int2 q = int2(b) * 4 + int2(x, y);
        if (tagged(q)) zmin = min(zmin, viewZ(q));
    }
    return zmin;
}
bool inSeedArea(uint2 b) { float2 e = (((float2)b + 0.5) * 4 / gSize - gPivotUV) / gRadiusUV; return dot(e, e) < 1; }
// pass 1: the nearest tagged object in the seed area (in third person, the player is the nearest one there)
[numthreads(8,8,1)] void csSeedNear(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= uint2(gBlocks))) return;
    float z = blockZmin(id.xy);
    if (z < gMaxZ && z > gMinZ && inSeedArea(id.xy)) InterlockedMax(gTrack[uint2(0, 0)], asuint(1000.0 - z));
}
// pass 3: centroid of the player's blocks
[numthreads(8,8,1)] void csBlockStats(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= uint2(gBlocks)) || gBLr[id.xy] < 0.5) return;
    InterlockedAdd(gTrack[uint2(1, 0)], 1u); InterlockedAdd(gTrack[uint2(2, 0)], id.x); InterlockedAdd(gTrack[uint2(3, 0)], id.y);
}
[numthreads(8,8,1)] void csBlockInit(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= uint2(gBlocks))) return;
    float zmin = 1e9;
    [unroll] for (int y = 0; y < 4; y++) [unroll] for (int x = 0; x < 4; x++) {
        int2 q = int2(id.xy) * 4 + int2(x, y);
        if (tagged(q)) zmin = min(zmin, viewZ(q));
    }
    bool has = zmin < 1e8 && zmin > gMinZ;
    float2 e = (((float2)id.xy + 0.5) * 4 / gSize - gPivotUV) / gRadiusUV;
    // seed: tagged blocks in the seed area within 1.2 m of the nearest tagged object there (the player), so a car
    // or character standing behind him is never taken as the seed
    uint t0 = gTrack[uint2(0, 0)];
    float zNear = t0 ? 1000.0 - asfloat(t0) : 0;
    bool seed = has && dot(e, e) < 1 && t0 != 0 && zmin <= zNear + 1.2;
    gBZ[id.xy] = has ? zmin : 0;
    gBL[id.xy] = seed ? 1 : 0;
}
// Grows the label across tagged blocks with continuous depth: 32 steps inside a 32x32 tile per dispatch.
groupshared float sZ[34][34]; groupshared float sL[34][34];
[numthreads(32,32,1)] void csBlockGrow(uint3 gid : SV_GroupID, uint3 lid : SV_GroupThreadID) {
    int2 base = int2(gid.xy) * 32 - 1;
    for (int i = lid.y * 32 + lid.x; i < 34 * 34; i += 1024) {
        int2 l = int2(i % 34, i / 34), g = base + l;
        bool inside = all(g >= 0) && all(g < int2(gBlocks));
        sZ[l.y][l.x] = inside ? gBZ[g] : 0; sL[l.y][l.x] = inside ? gBL[g] : 0;
    }
    GroupMemoryBarrierWithGroupSync();
    int2 c = int2(lid.xy) + 1;
    for (int it = 0; it < 32; it++) {
        float z = sZ[c.y][c.x];
        if (sL[c.y][c.x] < 0.5 && z > 0) {
            // 8-connected: a 1-pixel diagonal line (parachute lines, grapple) often passes from one 4x4 block to the
            // next through a corner only
            [unroll] for (int dy = -1; dy <= 1; dy++) [unroll] for (int dx = -1; dx <= 1; dx++)
                if ((dx != 0 || dy != 0) && sL[c.y + dy][c.x + dx] > 0.5 && zGrow(z, sZ[c.y + dy][c.x + dx])) sL[c.y][c.x] = 1;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    int2 g = base + c;
    if (all(g < int2(gBlocks)) && sL[c.y][c.x] > 0.5) gBL[g] = 1;
}
bool isPlayer(int2 q) {
    q = clamp(q, int2(0, 0), int2(gSize) - 1);
    float z = viewZ(q);
    if (z < gMinZ) return false;
    if (gUseStencil > 0.5) {
        if (!tagged(q)) return false;
        int2 b = q / 4;
        [unroll] for (int y = -1; y <= 1; y++) [unroll] for (int x = -1; x <= 1; x++) {
            int2 nb = clamp(b + int2(x, y), int2(0, 0), int2(gBlocks) - 1);
            if (gBLr[nb] > 0.5 && zClose(z, gBZr[nb])) return true;
        }
        return false;
    }
    float2 e = ((q + 0.5) / gSize - gPivotUV) / gRadiusUV;
    return dot(e, e) < 1 && z < gMaxZ;
}
[numthreads(8,8,1)] void csMask(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= uint2(gSize))) return;
    int2 p = int2(id.xy);
    bool m = isPlayer(p), core = m;
    // Grow by gGrowPx so the character's soft edge stays with him: anti-aliasing and JC3's motion blur smear his
    // colours a few pixels into the background, where depth/stencil say "background" -- left unmasked, those pixels
    // warp away with the background and leave an outline copy of him.
    if (!m && gUseStencil > 0.5 && gGrowPx > 0) {
        bool nearPlayer = false;   // cheap early-out: only pixels next to a player block can be in the grown ring
        int2 b = p / 4; int gb = (int)ceil(gGrowPx / 4);
        for (int y = -gb; y <= gb && !nearPlayer; y++) for (int x = -gb; x <= gb; x++)
            if (gBLr[clamp(b + int2(x, y), int2(0, 0), int2(gBlocks) - 1)] > 0.5) { nearPlayer = true; break; }
        if (nearPlayer) {
            static const float2 dirs[8] = {float2(1,0), float2(-1,0), float2(0,1), float2(0,-1), float2(0.7071,0.7071), float2(-0.7071,0.7071), float2(0.7071,-0.7071), float2(-0.7071,-0.7071)};
            // full ring only around his body (skin/clothes carry stencil bit 0x40: 0x52, 0x72); around thin gear,
            // grapple and parachute lines (0x12) a wide ring would freeze bands of background along them
            for (float r = 1.5; r <= gGrowPx + 0.01 && !m; r += 1.5)
                [unroll] for (int k = 0; k < 8; k++) {
                    int2 q = p + int2(round(dirs[k] * r));
                    if (isPlayer(q) && (r <= 1.5 || (((uint)round(gSten[clamp(q, int2(0, 0), int2(gSize) - 1)] * 255)) & 0x40) != 0)) { m = true; break; }
                }
        }
    }
    // core (the player himself) = 1, grown ring = 0.5: both are left in place by the warp, but the in-paint pass
    // replaces the ring with the correctly warped background next to it (no halo of stale background around him)
    gMask[id.xy] = core ? 1 : (m ? 0.5 : 0);
}

// In-paint pass after NVIDIA's warp. Where the warp uncovers something the frame never contained, the runtime
// copies the un-warped pixel from the same screen position (it also does this at random near holes). Those pixels
// are found (output == original at that position although the camera motion says the pixel should have moved),
// the reprojection is traced back through the depth buffer, and they are refilled: with the real source when one
// exists, otherwise with the farthest (background) candidate, so backgrounds stretch into gaps instead of objects
// leaving a duplicate behind. Off-screen sources are clamped to the frame edge.
cbuffer InpaintParams : register(b0) {
    row_major float4x4 gInvM;   // rendered clip -> target clip
    float2 gSz; float2 gBand;   // size; edge band in px (used only without history)
    row_major float4x4 gInvVPt; // target clip -> world (re-based on this frame's camera)
    row_major float4x4 gVPh;    // world (re-based on this frame's camera) -> history clip
    float gHistOn; float gHistDecay; float2 gPad;
    row_major float4x4 gVPp;    // world (re-based on this frame's camera) -> PREVIOUS RENDERED frame clip
    float gPrevOn; float3 gPad2;
};
Texture2D<float4> gW : register(t0);      // runtime output
Texture2D<float4> gH : register(t1);      // original (hudless) frame
Texture2D<float>  gD : register(t2);      // original depth (reversed)
Texture2D<float>  gM : register(t3);      // no-warp mask (character)
Texture2D<float4> gHist : register(t4);   // previous finished scene; alpha = confidence
Texture2D<float>  gStI : register(t5);    // stencil copy (bit 0x10 = movable object: player, vehicles, characters)
Texture2D<float4> gPH : register(t6);     // previous rendered game frame (scene colour)
Texture2D<float>  gPD : register(t7);     // its depth (reversed)
Texture2D<float>  gPS : register(t8);     // its stencil copy
SamplerState gLin : register(s0);
RWTexture2D<float4> gO : register(u0);
float2 ndcOf(float2 uv) { return float2(uv.x * 2 - 1, 1 - uv.y * 2); }
float2 uvOf(float2 ndc) { return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5); }
float3 fwdClip(float2 suv, float d) {      // rendered uv + depth -> target ndc (xy) and depth (z)
    float4 c = mul(float4(ndcOf(suv), d, 1), gInvM);
    return c.xyz / c.w;
}
float depthAt(float2 uv) { int2 q = clamp(int2(uv * gSz), int2(0, 0), int2(gSz) - 1); return gD.Load(int3(q, 0)); }
// A source pixel on or right beside the player is not usable as background: his soft (anti-aliased / motion-blurred)
// edge mixes his colours into it, and copying it into a hole draws an outline of him.
bool nearPlayer(float2 uv) {
    int2 q = clamp(int2(uv * gSz), int2(0, 0), int2(gSz) - 1);
    if (gM[q] > 0) return true;
    [unroll] for (int k = 0; k < 4; k++) {
        static const int2 o4[4] = {int2(3, 0), int2(-3, 0), int2(0, 3), int2(0, -3)};
        if (gM[clamp(q + o4[k], int2(0, 0), int2(gSz) - 1)] > 0) return true;
    }
    return false;
}
// first clean background pixel from uv, stepping away from the player along dir (in pixels)
float2 awayFromPlayer(float2 uv, float2 dir) {
    float2 d = length(dir) > 0.5 ? normalize(dir) : float2(1, 0);
    [loop] for (int i = 1; i <= 16; i++) {
        float2 c = uv + d * (i * 2.0) / gSz;
        if (!nearPlayer(c)) return c;
    }
    return uv;
}
void findSource(float2 p, out float2 s, out float err, out float2 best, out float bestD) {
    s = p; best = p; err = 1; bestD = 2;
    [loop] for (int i = 0; i < 8; i++) {
        float d = depthAt(s);
        if (d < bestD) { bestD = d; best = s; }                // reversed depth: smaller = farther
        float2 delta = p - uvOf(fwdClip(s, d).xy);
        err = length(delta * gSz);
        if (err < 0.5) break;
        s += delta;
    }
}
// Prior-frame fill: the uncovered background at output uv p, at target depth zt, looked up in the previous
// finished image. Returns alpha 0 when it is not available there.
// Prior RENDERED frame: what the game actually drew a frame ago, with its depth. The uncovered point (output uv p
// at target depth zt) is projected into that frame; it is used only if that frame's depth there agrees (the point
// was visible, not hidden behind something nearer) and it is not a movable object.
float4 fromPrevRendered(float2 p, float zt) {
    if (gPrevOn < 0.5) return 0;
    float4 w = mul(float4(ndcOf(p), zt, 1), gInvVPt); w /= w.w;
    float4 pc = mul(float4(w.xyz, 1), gVPp);
    if (pc.w <= 1e-4) return 0;
    float3 pn = pc.xyz / pc.w;
    float2 uv = uvOf(pn.xy);
    if (any(uv < 0.001) || any(uv > 0.999)) return 0;
    int2 q = int2(uv * gSz);
    float dPrev = gPD.Load(int3(q, 0)), dExp = pn.z;            // reversed depth: larger = nearer
    if (dPrev > dExp * 1.03 + 1e-6) return 0;                    // something nearer covered it in that frame
    if ((((uint)round(gPS.Load(int3(q, 0)) * 255)) & 0x10) != 0) return 0;
    return float4(gPH.SampleLevel(gLin, uv, 0).rgb, 1);
}
float4 fromHistory(float2 p, float zt) {
    if (gHistOn < 0.5) return 0;
    float4 w = mul(float4(ndcOf(p), zt, 1), gInvVPt); w /= w.w;
    float4 hc = mul(float4(w.xyz, 1), gVPh);
    if (hc.w <= 1e-4) return 0;
    float2 uv = uvOf(hc.xy / hc.w);
    if (any(uv < 0.001) || any(uv > 0.999)) return 0;
    float4 h = gHist.SampleLevel(gLin, uv, 0);
    return float4(h.rgb, h.a * gHistDecay);
}
[numthreads(8,8,1)] void csInpaint(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= uint2(gSz))) return;
    float4 o = gW[id.xy];
    float2 p = (id.xy + 0.5) / gSz;
    float2 px = id.xy + 0.5;
    bool histOn = gHistOn > 0.5;
    bool nearEdge = !histOn && (px.x < gBand.x || px.x > gSz.x - gBand.x || px.y < gBand.y || px.y > gSz.y - gBand.y);
    // alpha = confidence of the pixel as BACKGROUND for later frames; the character is tagged 0 so the prior-frame
    // fill can never paste pieces of the character around itself
    float mv = gM[id.xy];
    if (mv > 0.75) { gO[id.xy] = float4(o.rgb, 0); return; }                           // the player: as rendered
    if (mv > 0.25) {
        // ring around the player: take the nearest already-warped background pixel just outside the ring
        static const int2 d8[8] = {int2(1,0), int2(-1,0), int2(0,1), int2(0,-1), int2(1,1), int2(-1,1), int2(1,-1), int2(-1,-1)};
        [loop] for (int r = 1; r <= 12; r++) {
            [unroll] for (int k = 0; k < 8; k++) {
                int2 q = clamp(int2(id.xy) + d8[k] * r, int2(0, 0), int2(gSz) - 1);
                if (gM[q] == 0) { gO[id.xy] = float4(gW[q].rgb, 0); return; }
            }
        }
        gO[id.xy] = float4(o.rgb, 0); return;
    }
    // movable objects (vehicles, other characters, the player's gear) move by themselves between frames, so they are
    // never valid as prior-frame background: tag them alpha 0 as well
    float bgOk = ((((uint)round(gStI[id.xy] * 255)) & 0x10) != 0) ? 0 : 1;
    // Hairline gaps next to / inside the character (between its masked and unmasked parts) are part of the
    // character, not uncovered background: keep the runtime's pixel (the character's own colour) there.
    [unroll] for (int k = 0; k < 8; k++) {
        static const int2 dirs[8] = {int2(1,0), int2(-1,0), int2(0,1), int2(0,-1), int2(1,1), int2(-1,1), int2(1,-1), int2(-1,-1)};
        int2 q1 = clamp(int2(id.xy) + dirs[k] * 3, int2(0, 0), int2(gSz) - 1), q2 = clamp(int2(id.xy) + dirs[k] * 7, int2(0, 0), int2(gSz) - 1);
        // only where the runtime's (un-warped) pixel is itself part of the player / his gear: a hairline gap
        // inside him. Un-warped BACKGROUND next to a thin line is the runtime's random fallback and is repaired below.
        if ((gM[q1] > 0 || gM[q2] > 0) && ((((uint)round(gStI[id.xy] * 255)) & 0x10) != 0)) { gO[id.xy] = float4(o.rgb, 0); return; }
    }
    if (!nearEdge && any(o.rgb != gH[id.xy].rgb)) { gO[id.xy] = float4(o.rgb, bgOk); return; }  // warped normally
    // Small holes (the runtime's random fallback speckle, 1-3 px): the correct content is the properly warped
    // pixels right next to them. A reprojection search here can lock onto the depth of a thin near object (a
    // parachute line) and pull in background from the wrong place.
    if (!nearEdge) {
        // genuine speckle only: warped pixels on at least 6 of the 8 sides within 2 px. At the EDGE of a real gap
        // (beside a tree, a pole) only one side is warped, and averaging there smears the object into the gap.
        float3 acc = 0; int dirs = 0;
        static const int2 d8[8] = {int2(1,0), int2(-1,0), int2(0,1), int2(0,-1), int2(1,1), int2(-1,1), int2(1,-1), int2(-1,-1)};
        [unroll] for (int k = 0; k < 8; k++) {
            [unroll] for (int r = 1; r <= 2; r++) {
                int2 q = clamp(int2(id.xy) + d8[k] * r, int2(0, 0), int2(gSz) - 1);
                float4 w = gW[q];
                if (gM[q] == 0 && any(w.rgb != gH[q].rgb)) { acc += w.rgb; dirs++; break; }
            }
        }
        if (dirs >= 6) { gO[id.xy] = float4(acc / dirs, bgOk); return; }
    }
    float2 s, best; float err, bestD;
    findSource(p, s, err, best, bestD);
    float2 dpx = (s - p) * gSz;
    if (length(dpx) < 1.0 && err < 0.5) { gO[id.xy] = float4(o.rgb, bgOk); return; }  // does not move
    bool onScreen = all(s >= 0) && all(s <= 1);
    if (err < 0.5 && onScreen && !nearEdge && !nearPlayer(s)) {                         // runtime fallback pixel with a real source
        int2 q = int2(s * gSz); gO[id.xy] = float4(gH.Load(int3(q, 0)).rgb, ((((uint)round(gStI[q] * 255)) & 0x10) != 0) ? 0 : 1); return;
    }
    // A true hole: background uncovered by the warp (beside the character, or beyond the screen edge).
    // 1) prior frame, at the depth of the background next to the hole
    float zt = fwdClip(best, bestD).z;
    float4 pr = fromPrevRendered(p, zt);
    if (pr.a > 0.5) { gO[id.xy] = float4(pr.rgb, 0.9); return; }
    float4 h = fromHistory(p, zt);
    if (h.a > 0.6) { gO[id.xy] = h; return; }   // bilinear alpha < 0.6 = touches the character or is stale
    // 2) narrow gaps (e.g. the strip uncovered beside a thin near object): continue the correctly warped image
    //    from the nearest warped background pixel, so the background stays continuous across the strip
    if (!nearEdge) {
        // blend the first warped pixel found in every direction (weighted by 1/distance): a smooth fill. Taking only
        // the single nearest one makes neighbouring pixels pick different directions and draws star-shaped streaks.
        static const int2 d8[8] = {int2(1,0), int2(-1,0), int2(0,1), int2(0,-1), int2(1,1), int2(-1,1), int2(1,-1), int2(-1,-1)};
        float3 acc = 0; float wsum = 0; int hits = 0, sides = 0;
        [unroll] for (int k = 0; k < 8; k++) {
            [loop] for (int r = 2; r <= 16; r++) {
                int2 q = clamp(int2(id.xy) + d8[k] * r, int2(0, 0), int2(gSz) - 1);
                float4 w = gW[q];
                if (gM[q] == 0 && any(w.rgb != gH[q].rgb)) { float wt = 1.0 / r; acc += w.rgb * wt; wsum += wt; hits++; sides |= 1 << k; break; }
            }
        }
        // a narrow gap has warped background on opposite sides (left+right, up+down or a diagonal pair)
        bool opposite = ((sides & 3) == 3) || ((sides & 12) == 12) || ((sides & 0x90) == 0x90) || ((sides & 0x60) == 0x60);
        if (hits >= 3 && opposite) { gO[id.xy] = float4(acc / wsum, 0.3); return; }
    }
    // 2) no history: ease the shift toward the screen edge (edge band), or stretch the background
    if (nearEdge) {
        float2 toEdge = float2(dpx.x > 0 ? gSz.x - px.x : px.x, dpx.y > 0 ? gSz.y - px.y : px.y);
        float2 f = smoothstep(0, 1, toEdge / max(3 * abs(dpx), 1));
        gO[id.xy] = float4(gH.SampleLevel(gLin, p + (s - p) * f, 0).rgb, 0.3);
        return;
    }
    float2 src = best;
    if (nearPlayer(src)) src = awayFromPlayer(src, (src - p) * gSz);   // never stretch the player's own edge
    int2 q = clamp(int2(src * gSz), int2(0, 0), int2(gSz) - 1);
    gO[id.xy] = float4(gH.Load(int3(q, 0)).rgb, 0.3);
}
)";
static ID3D11ComputeShader* compileCS(const char* entry) {
    ID3DBlob *b = nullptr, *e = nullptr;
    if (FAILED(D3DCompile(kShaders, strlen(kShaders), "jc3reflex2", nullptr, nullptr, entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &e))) {
        logf("shader %s failed: %s", entry, e ? (const char*)e->GetBufferPointer() : "?"); rel(e); return nullptr;
    }
    ID3D11ComputeShader* cs = nullptr; g_dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs); rel(b);
    return cs;
}

static bool ensureSized() {
    if (!g_bb) return false;
    D3D11_TEXTURE2D_DESC bd; g_bb->GetDesc(&bd);
    if (bd.Width == g_w && bd.Height == g_h && g_hudless) return true;
    releaseSized();
    g_w = bd.Width; g_h = bd.Height;
    auto mk = [&](DXGI_FORMAT f, UINT bind) { D3D11_TEXTURE2D_DESC d{g_w, g_h, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
        ID3D11Texture2D* t = nullptr; if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &t))) logf("CreateTexture2D fmt %u failed", f); return t; };
    DXGI_FORMAT cf = bd.Format;  // R8G8B8A8_UNORM in JC3
    g_hudless = mk(cf, D3D11_BIND_SHADER_RESOURCE);
    g_depthF = mk(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    g_warped = mk(cf, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    g_final = mk(cf, D3D11_BIND_UNORDERED_ACCESS);
    if (!g_hudless || !g_depthF || !g_warped || !g_final) return false;
    g_dev->CreateShaderResourceView(g_hudless, nullptr, &g_hudlessSRV);
    g_dev->CreateShaderResourceView(g_warped, nullptr, &g_warpedSRV);
    g_dev->CreateUnorderedAccessView(g_depthF, nullptr, &g_depthUAV);
    g_dev->CreateUnorderedAccessView(g_final, nullptr, &g_finalUAV);
    g_dev->CreateShaderResourceView(g_depthF, nullptr, &g_depthFSRV);
    g_mask = mk(DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    if (g_mask) { g_dev->CreateUnorderedAccessView(g_mask, nullptr, &g_maskUAV); g_dev->CreateShaderResourceView(g_mask, nullptr, &g_maskSRV); }
    g_fixed = mk(cf, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    if (g_fixed) { g_dev->CreateUnorderedAccessView(g_fixed, nullptr, &g_fixedUAV); g_dev->CreateShaderResourceView(g_fixed, nullptr, &g_fixedSRV); }
    g_stencilTex = mk(DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    {   // 4x4-pixel blocks for the connected character fill
        D3D11_TEXTURE2D_DESC bd{(g_w + 3) / 4, (g_h + 3) / 4, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        if (SUCCEEDED(g_dev->CreateTexture2D(&bd, nullptr, &g_blockZ)) && SUCCEEDED(g_dev->CreateTexture2D(&bd, nullptr, &g_blockL))) {
            g_dev->CreateUnorderedAccessView(g_blockZ, nullptr, &g_blockZUAV); g_dev->CreateShaderResourceView(g_blockZ, nullptr, &g_blockZSRV);
            g_dev->CreateUnorderedAccessView(g_blockL, nullptr, &g_blockLUAV); g_dev->CreateShaderResourceView(g_blockL, nullptr, &g_blockLSRV);
        }
        D3D11_TEXTURE2D_DESC zd{4, 1, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        if (SUCCEEDED(g_dev->CreateTexture2D(&zd, nullptr, &g_seedZ))) g_dev->CreateUnorderedAccessView(g_seedZ, nullptr, &g_seedZUAV);
        zd.Usage = D3D11_USAGE_STAGING; zd.BindFlags = 0; zd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& t : g_seedStage) g_dev->CreateTexture2D(&zd, nullptr, &t);
    }
    if (g_stencilTex) { g_dev->CreateUnorderedAccessView(g_stencilTex, nullptr, &g_stencilUAV); g_dev->CreateShaderResourceView(g_stencilTex, nullptr, &g_stencilTexSRV); }
    g_uiSrc = mk(cf, D3D11_BIND_SHADER_RESOURCE);
    if (g_uiSrc) g_dev->CreateShaderResourceView(g_uiSrc, nullptr, &g_uiSrcSRV);
    for (auto& ps : g_prev) {
        ps.hud = mk(cf, D3D11_BIND_SHADER_RESOURCE); ps.dep = mk(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE); ps.sten = mk(DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        if (ps.hud) g_dev->CreateShaderResourceView(ps.hud, nullptr, &ps.hudS);
        if (ps.dep) g_dev->CreateShaderResourceView(ps.dep, nullptr, &ps.depS);
        if (ps.sten) g_dev->CreateShaderResourceView(ps.sten, nullptr, &ps.stenS);
    }
    g_history = mk(cf, D3D11_BIND_SHADER_RESOURCE);
    if (g_history) g_dev->CreateShaderResourceView(g_history, nullptr, &g_historySRV);
    if (bd.BindFlags & D3D11_BIND_SHADER_RESOURCE) g_dev->CreateShaderResourceView(g_bb, nullptr, &g_bbSRV);
    g_dev->CreateRenderTargetView(g_bb, nullptr, &g_bbRTV);
    logf("resources created %ux%u fmt=%u bbSRV=%d", g_w, g_h, cf, g_bbSRV != nullptr);
    return true;
}

// ============================================================ NGX Frame Warp (D3D11 path)
static void ngxInit() {
    if (g_ngxReady || g_ngxStatus != "not initialised") return;
    std::wstring dll = g_dir + L"nvngx_latewarp.dll";
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) { g_ngxStatus = "nvngx_latewarp.dll missing"; logf("%s", g_ngxStatus.c_str()); return; }
    std::wstring logDir = g_dir + L"JC3Reflex2_ngx";
    CreateDirectoryW(logDir.c_str(), nullptr);
    const wchar_t* paths[] = {g_dir.c_str()};
    NVSDK_NGX_FeatureCommonInfo common{}; common.PathListInfo.Path = paths; common.PathListInfo.Length = 1;
    common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    NVSDK_NGX_Result r = NVSDK_NGX_D3D11_Init(kAppId, logDir.c_str(), g_dev, &common, NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(r)) { char b[64]; snprintf(b, 64, "NGX init failed 0x%08X", r); g_ngxStatus = b; logf("%s", b); return; }
    IDXGIDevice* dx; IDXGIAdapter* ad = nullptr;
    if (SUCCEEDED(g_dev->QueryInterface(IID_PPV_ARGS(&dx)))) { dx->GetAdapter(&ad); dx->Release(); }
    NVSDK_NGX_FeatureDiscoveryInfo info{}; info.SDKVersion = NVSDK_NGX_Version_API; info.FeatureID = NVSDK_NGX_Feature_Reserved15;
    info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id; info.Identifier.v.ApplicationId = kAppId;
    info.ApplicationDataPath = logDir.c_str(); info.FeatureInfo = &common;
    NVSDK_NGX_FeatureRequirement req{};
    r = NVSDK_NGX_D3D11_GetFeatureRequirements(ad, &info, &req);
    rel(ad);
    if (NVSDK_NGX_FAILED(r) || req.FeatureSupported != 0) {
        char b[96]; snprintf(b, 96, "Frame Warp unsupported (0x%08X, bits 0x%X)", r, req.FeatureSupported); g_ngxStatus = b; logf("%s", b); return;
    }
    NVSDK_NGX_D3D11_AllocateParameters(&g_ngxParams);
    g_ngxReady = true; g_ngxStatus = "ready";
    logf("NGX Frame Warp ready (D3D11)");
}
static bool ngxEvaluate(const float* tW2V, const float* tV2C, const float* rW2V, const float* rV2C) {
    NVSDK_NGX_Parameter* p = g_ngxParams;
    if (!g_ngxFeature || g_ngxW != g_w || g_ngxH != g_h) {
        if (g_ngxFeature) { NVSDK_NGX_D3D11_ReleaseFeature(g_ngxFeature); g_ngxFeature = nullptr; }
        p->Set("Latewarp.Output.Width", g_w); p->Set("Latewarp.Output.Height", g_h);
        NVSDK_NGX_Result r = NVSDK_NGX_D3D11_CreateFeature(g_ctx, NVSDK_NGX_Feature_Reserved15, p, &g_ngxFeature);
        if (NVSDK_NGX_FAILED(r)) { char b[64]; snprintf(b, 64, "CreateFeature failed 0x%08X", r); g_ngxStatus = b; logf("%s", b); g_ngxReady = false; return false; }
        g_ngxW = g_w; g_ngxH = g_h; logf("Frame Warp feature created %ux%u", g_w, g_h);
    }
    static float m[4][16];
    memcpy(m[0], tW2V, 64); memcpy(m[1], tV2C, 64); memcpy(m[2], rW2V, 64); memcpy(m[3], rV2C, 64);
    if (S.forceScatter) {
        // Below 2 degrees between the two views the runtime uses a single "gather" kernel that takes the depth at the
        // OUTPUT pixel: next to a thin near object (parachute lines, grapple, poles) it moves the background by the
        // near object's depth and leaves bands of displaced scenery. A 10 degree rotation folded into the target view
        // and cancelled in the target projection leaves the warp identical (clip = world*V*P is unchanged) but makes
        // the runtime take its depth-tested scatter path, where the nearest surface correctly wins.
        XMMATRIX X = XMMatrixRotationRollPitchYaw(0.f, XMConvertToRadians(10.f), 0.f);
        XMStoreFloat4x4((XMFLOAT4X4*)m[0], XMLoadFloat4x4((XMFLOAT4X4*)tW2V) * X);
        XMStoreFloat4x4((XMFLOAT4X4*)m[1], XMMatrixInverse(nullptr, X) * XMLoadFloat4x4((XMFLOAT4X4*)tV2C));
    }
    p->Set("Latewarp.HudlessColor", (ID3D11Resource*)g_hudless);
    p->Set("Depth", (ID3D11Resource*)g_depthF);
    p->Set("Output", (ID3D11Resource*)g_warped);
    p->Set("Latewarp.Backbuffer", (ID3D11Resource*)nullptr);
    p->Set("Latewarp.UIColorAlpha", (ID3D11Resource*)nullptr);
    p->Set("Latewarp.NoWarpMask", (ID3D11Resource*)(g_maskUsed ? g_mask : nullptr));
    p->Set("MotionVectors", (ID3D11Resource*)nullptr);
    p->Set("Latewarp.WorldToViewMatrix", (void*)m[0]);
    p->Set("Latewarp.ViewToClipMatrix", (void*)m[1]);
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", (void*)m[2]);
    p->Set("Latewarp.PrevRenderedViewToClipMatrix", (void*)m[3]);
    p->Set("Latewarp.DepthInverted", 1u);   // JC3: reversed, infinite far plane (depth cleared to 0)
    p->Set("Latewarp.IsRenderedFrame", 0u);
    p->Set("Latewarp.EvalFlags", 0u);
    p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
    static unsigned fid; p->Set("Latewarp.FrameID", ++fid);
    NVSDK_NGX_Result r = NVSDK_NGX_D3D11_EvaluateFeature(g_ctx, g_ngxFeature, p, nullptr);
    if (NVSDK_NGX_FAILED(r)) {
        if (g_warpFails++ < 5) logf("Evaluate failed 0x%08X", r);
        char b[64]; snprintf(b, 64, "Evaluate failed 0x%08X", r); g_ngxStatus = b;
        return false;
    }
    g_ngxStatus = "ok";
    return true;
}

// ============================================================ camera maths
static void yawPitchOf(const float* vi, float& yaw, float& pitch) {
    // camera forward = -z axis of the camera-to-world matrix (row 2), right-handed view space
    float fx = -vi[8], fy = -vi[9], fz = -vi[10];
    yaw = atan2f(fx, fz);
    pitch = asinf(std::clamp(fy, -1.f, 1.f));
}
static float wrapPi(float a) { while (a > XM_PI) a -= XM_2PI; while (a < -XM_PI) a += XM_2PI; return a; }

// Sensitivity calibration. The game turns each poll's counts over ~30 ms starting ~8 ms later; the counts it has been
// handed are therefore turned into a modelled camera position G(t). Over 50 ms windows the camera's real movement is
// regressed on G's movement: unbiased by the game's lag (the old per-poll estimate read 20-35% low).
static void calibrateWindows(float yaw, float pitch) {
    static struct { double t; float yaw, pitch; } ring[64]; static int head, count;
    static double sxyY, sxxY, sxyP, sxxP;
    if (!sxxY) {
        if (!(fabsf(S.yawPerCount) > 3e-4f && fabsf(S.yawPerCount) < 6e-3f)) S.yawPerCount = -0.0013f;
        if (!(fabsf(S.pitchPerCount) > 3e-4f && fabsf(S.pitchPerCount) < 6e-3f)) S.pitchPerCount = -0.0013f;
        const double W = 40.0 * 150 * 150; sxyY = S.yawPerCount * W; sxxY = W; sxyP = S.pitchPerCount * W; sxxP = W;
    }
    double t = nowMs();
    ring[head] = {t, yaw, pitch}; head = (head + 1) % 64; if (count < 64) count++;
    for (int k = 1; k < count; k++) {   // the camera sample ~50 ms ago
        int j = (head - 1 - k + 128) % 64;
        double t0 = ring[j].t;
        if (t - t0 < 50.0) continue;
        if (t - t0 > 120.0) break;
        // movement of the modelled camera between t0 and t: every poll's batch, turned linearly over 30 ms starting
        // 8 ms after the poll (polls that had finished turning before t0 contribute nothing)
        double dgx = 0, dgy = 0;
        {
            std::lock_guard<std::mutex> lk(g_mouseMx);
            for (int q = 0; q < g_pollCount; q++) {
                int pi = (g_pollHead - 1 - q + 64) % 32;
                auto f = [&](double tt) { double u = (tt - (g_polls[pi].t + 8.0)) / 30.0; return u <= 0 ? 0.0 : (u >= 1 ? 1.0 : u); };
                double w = f(t) - f(t0);
                dgx += g_polls[pi].bx * w; dgy += g_polls[pi].by * w;
            }
        }
        double dyaw = wrapPi(yaw - ring[j].yaw), dp = pitch - ring[j].pitch;
        // Only windows where the camera visibly followed the mouse: in menus, the map, cutscenes or a vehicle camera
        // the mouse moves and the camera does not (or follows something else), and learning from that would pull the
        // sensitivity towards zero. (A window turning less than a quarter of what the current estimate expects, or
        // the wrong way, is not the mouse turning the camera.)
        auto follows = [](double turned, double expected) { return turned * expected > 0 && fabs(turned) > 0.25 * fabs(expected) && fabs(turned) < 4 * fabs(expected); };
        if (fabs(dgx) > 10 && fabs(dyaw) < 1.0 && follows(dyaw, S.yawPerCount * dgx)) { sxyY = sxyY * 0.998 + dyaw * dgx; sxxY = sxxY * 0.998 + dgx * dgx; }
        if (fabs(dgy) > 10 && fabs(dp) < 0.6 && fabsf(pitch) < 1.0f && fabsf(ring[j].pitch) < 1.0f && follows(dp, S.pitchPerCount * dgy)) { sxyP = sxyP * 0.998 + dp * dgy; sxxP = sxxP * 0.998 + dgy * dgy; }
        break;
    }
    auto plausible = [](double k) { return fabs(k) > 3e-4 && fabs(k) < 6e-3; };   // rad per count (measured: ~1.3e-3)
    if (plausible(sxyY / sxxY)) S.yawPerCount = float(sxyY / sxxY);
    if (plausible(sxyP / sxxP)) S.pitchPerCount = float(sxyP / sxxP);
    S.calibrated = 1;
    static double lastSave; if (t - lastSave > 10000) { lastSave = t; iniW(L"YawPerCount", S.yawPerCount); iniW(L"PitchPerCount", S.pitchPerCount); iniW(L"Calibrated", 1, true); }
}
static void calibrationAndPivotUpdate() {
    float yaw, pitch; yawPitchOf(g_camViG, yaw, pitch);
    calibrateWindows(yaw, pitch);
    // third-person pivot: c_i + q R_i = c_j + q R_j  ->  q (R_i - R_j) = c_j - c_i, solved by least squares
    if (g_prevCamValid) {
        float dyaw = fabsf(wrapPi(yaw - g_prevYaw)), dp = fabsf(pitch - g_prevPitch);
        if (dyaw + dp > XMConvertToRadians(0.4f) && dyaw + dp < XMConvertToRadians(20.f)) {
            float D[9], e[3];
            for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) D[r * 3 + c] = g_prevVi[r * 4 + c] - g_camViG[r * 4 + c];
            for (int c = 0; c < 3; c++) e[c] = g_camViG[12 + c] - g_prevVi[12 + c];
            // q (1x3) * D (3x3) = e  ->  D^T q^T = e^T ; normal equations (D D^T) q = D e
            for (int i = 0; i < 9; i++) g_pvA[i] *= 0.995;
            for (int i = 0; i < 3; i++) g_pvB[i] *= 0.995;
            for (int i = 0; i < 3; i++) {
                for (int j = 0; j < 3; j++) { double s = 0; for (int k = 0; k < 3; k++) s += D[i * 3 + k] * D[j * 3 + k]; g_pvA[i * 3 + j] += s; }
                double s = 0; for (int k = 0; k < 3; k++) s += D[i * 3 + k] * e[k]; g_pvB[i] += s;
            }
            g_pvN++;
            if (g_pvN > 20) {
                // Ridge term pulls unobservable directions toward the current estimate: turning left/right alone
                // says nothing about the pivot height, so without it the height drifts and Rico ghosts.
                double lam = 0.05 * (g_pvA[0] + g_pvA[4] + g_pvA[8]) / 3.0 + 1e-6;
                XMMATRIX A = XMMatrixSet(float(g_pvA[0] + lam), (float)g_pvA[1], (float)g_pvA[2], 0, (float)g_pvA[3], float(g_pvA[4] + lam), (float)g_pvA[5], 0,
                                         (float)g_pvA[6], (float)g_pvA[7], float(g_pvA[8] + lam), 0, 0, 0, 0, 1);
                XMVECTOR det; XMMATRIX Ai = XMMatrixInverse(&det, A);
                if (fabsf(XMVectorGetX(det)) > 1e-12f) {
                    XMVECTOR bv = XMVectorSet(float(g_pvB[0] + lam * g_pivotQ.x), float(g_pvB[1] + lam * g_pivotQ.y), float(g_pvB[2] + lam * g_pivotQ.z), 0);
                    XMVECTOR q = XMVector3TransformNormal(bv, XMMatrixTranspose(Ai));
                    XMFLOAT3 qf; XMStoreFloat3(&qf, q);
                    if (qf.z < -0.5f && qf.z > -25.f && fabsf(qf.x) < 4.f) {
                        // height is not learnt: JC3's camera rises/falls on a curve with pitch, so a fixed height fits best
                        g_pivotQ.x += (qf.x - g_pivotQ.x) * 0.05f; g_pivotQ.z += (qf.z - g_pivotQ.z) * 0.05f;
                    }
                }
            }
        }
    }
    memcpy(g_prevVi, g_camViG, 64); g_prevYaw = yaw; g_prevPitch = pitch; g_prevCamValid = true;
}

// Builds the target camera: the rendered camera orbited around the player by the not-yet-consumed mouse movement.
// World is re-based on the rendered camera position for precision (JC3 coordinates reach 10^4 m).
// JC3 does not step its camera at each 30 Hz mouse poll: it spreads the counts consumed at a poll over the
// following frames. The camera the game shows is therefore behind the hand by
//   (counts not yet consumed) + (part of the latest consumed batch the game has not turned through yet).
// The second part is measured from the camera itself: batch angle minus the angle turned since the batch began.
static unsigned g_batchSeen; static float g_b0Yaw, g_b0Pitch, g_bYaw, g_bPitch; static bool g_bValid;
static float g_remYaw, g_remPitch;
static float batchRemainder(float total, float turned) {
    float r = total - turned;
    return total >= 0 ? std::clamp(r, 0.f, total) : std::clamp(r, total, 0.f);
}
static void trackBatch() {
    if (!g_haveCam) { g_remYaw = g_remPitch = 0; return; }
    float yaw, pitch; yawPitchOf(g_camViG, yaw, pitch);
    unsigned seq; long bx, by;
    { std::lock_guard<std::mutex> lk(g_mouseMx); seq = g_batchSeq; bx = g_batchX; by = g_batchY; }
    if (seq != g_batchSeen) {
        // Calibration, unbiased by the game's lag: the angle turned between two batch starts is k * (previous batch).
        static long prevBx, prevBy; static bool havePrev;
        static double sxyY, sxxY, sxyP, sxxP; static int nY;
        if (!sxxY) {  // seed with the saved value so it cannot drift on a few odd samples
            const double W = 20.0 * 300 * 300;
            if (S.yawPerCount) { sxyY = S.yawPerCount * W; sxxY = W; }
            if (S.pitchPerCount) { sxyP = S.pitchPerCount * W; sxxP = W; }
        }
        if (havePrev && g_bValid) {
            double ty = wrapPi(yaw - g_b0Yaw), tp = pitch - g_b0Pitch;
            if (abs(prevBx) > 20 && fabs(ty) < 1.5) { sxyY = sxyY * 0.995 + ty * prevBx; sxxY = sxxY * 0.995 + double(prevBx) * prevBx; nY++; }
            if (abs(prevBy) > 20 && fabs(tp) < 0.8 && fabsf(pitch) < 1.1f && fabsf(g_b0Pitch) < 1.1f) { sxyP = sxyP * 0.995 + tp * prevBy; sxxP = sxxP * 0.995 + double(prevBy) * prevBy; }
            if (false && sxxY > 0 && (nY >= 15 || S.calibrated)) {   // replaced by calibrateWindows()
                S.yawPerCount = float(sxyY / sxxY);
                S.pitchPerCount = sxxP > 0 ? float(sxyP / sxxP) : S.yawPerCount;
                if (!S.calibrated) logf("calibrated: yaw %.6g rad/count, pitch %.6g rad/count", S.yawPerCount, S.pitchPerCount);
                S.calibrated = 1;
                static double lastSave; double t = nowMs();
                if (t - lastSave > 10000) { lastSave = t; iniW(L"YawPerCount", S.yawPerCount); iniW(L"PitchPerCount", S.pitchPerCount); iniW(L"Calibrated", 1, true); }
            }
        }
        prevBx = bx; prevBy = by; havePrev = true;
        g_batchSeen = seq; g_bValid = true;
        g_b0Yaw = yaw; g_b0Pitch = pitch;  // this frame's camera does not include the new batch yet
        g_bYaw = S.yawPerCount * bx; g_bPitch = S.pitchPerCount * by;
    }
    if (!g_bValid) { g_remYaw = g_remPitch = 0; return; }
    g_remYaw = batchRemainder(g_bYaw, wrapPi(yaw - g_b0Yaw));
    g_remPitch = batchRemainder(g_bPitch, pitch - g_b0Pitch);
}

static void handAt(double t, double winMs, double& hx, double& hy);
static bool mouseStillFor(double t, double ms);
static bool displayWarpWanted();
static void velocity(double t, double winMs, double& vx, double& vy);
// Display-rate warp state: the raw (unlimited) warp of the game frame and the hand position it was computed for.
// Extra presents between game frames warp the same frame by that plus the hand's movement since.
static float g_baseYaw, g_basePitch; static double g_baseHandX, g_baseHandY;
// The point the third-person camera orbits (Rico), in camera space.
static XMVECTOR orbitPivotQ() {
    XMVECTOR q = S.pivotDistance > 0 ? XMVectorSet(0, 0, -S.pivotDistance, 0) : XMLoadFloat3(&g_pivotQ);
    // the player's measured distance (from his own pixels) beats the learned one, especially when the camera mode
    // changes (parachute, vehicles sit further back): keep the learned direction, use the measured distance
    if (S.pivotDistance <= 0 && g_playerDistT > 0 && nowMs() - g_playerDistT < 250 && g_pivotQ.z < -0.1f)
        q = XMVectorScale(q, g_playerDist / -g_pivotQ.z);
    return q;
}
static bool buildTarget(float outTV[16], float outRV[16], float& yawDeg, float& pitchDeg, bool extra = false) {
    double px, py, lastPoll, hx, hy;
    {
        std::lock_guard<std::mutex> lk(g_mouseMx);
        handAt(nowMs(), S.smoothMs, hx, hy);
        px = hx - (double)g_consumedX; py = hy - (double)g_consumedY;   // smoothed counts the game has not been given
        lastPoll = g_lastGamePoll;
    }
    float yaw, pitch;
    // Strength scales the gap between the game frame's camera and the hand at the moment the frame is presented;
    // extra presents then follow the hand's movement since 1:1, so the next game frame only jumps by
    // (1 - strength) x the change in prediction error, not by (1 - strength) x the whole camera movement.
    if (!extra) {
        if (nowMs() - lastPoll > 120) return false;  // game is not reading the mouse (menu, map, paused)
        yaw = S.yawPerCount * (float)px + g_remYaw; pitch = S.pitchPerCount * (float)py + g_remPitch;
        g_baseYaw = yaw; g_basePitch = pitch; g_baseHandX = hx; g_baseHandY = hy;
    } else {
        // Safety: between two game frames the hand cannot plausibly turn the view more than ~30 degrees; anything
        // beyond that is bad input (or a bug) and must not tear the picture apart
        float dYaw = S.yawPerCount * (float)(hx - g_baseHandX), dPitch = S.pitchPerCount * (float)(hy - g_baseHandY);
        const float maxStep = XMConvertToRadians(30.f);
        yaw = g_baseYaw + std::clamp(dYaw, -maxStep, maxStep);
        pitch = g_basePitch + std::clamp(dPitch, -maxStep, maxStep);
    }
    // strength scales the correction; the limit is a smooth saturation (a hard clamp makes the image jump
    // every time a fast swing enters or leaves it)
    // The warp always follows the hand 1:1 for small and medium errors (no scaling: scaling made the look-ahead
    // overshoot show as a bounce on stops, and switching scale by direction made steady turns jitter as the error
    // flips around zero). Strength instead sets how far a FORWARD warp may go (render behind the hand: it uncovers
    // scenery that was never rendered, the artifact-prone case); backward warps (render ahead, uncovering what was on
    // screen a moment ago) keep the full limit. Both limits are smooth (tanh) with slope 1 at zero, so the direction
    // switching sign does not move the picture at all.
    double vx, vy;
    { std::lock_guard<std::mutex> lk(g_mouseMx); velocity(nowMs(), 40.0, vx, vy); }
    float dirYaw = S.yawPerCount * (float)vx, dirPitch = S.pitchPerCount * (float)vy;   // hand direction (angle units)
    float full = XMConvertToRadians(std::max(S.maxWarpDeg, 1.f)), fwd = std::max(full * S.strength, XMConvertToRadians(1.f));
    {   // the limits apply to the warp itself: from the drawn camera (game camera + draw-ahead turn) to the target
        float wy = yaw - g_daFrameYaw, wp = pitch - g_daFramePitch;
        float ly = wy * dirYaw > 0 ? fwd : full, lp = wp * dirPitch > 0 ? fwd : full;
        yaw = g_daFrameYaw + ly * tanhf(wy / ly); pitch = g_daFramePitch + lp * tanhf(wp / lp);
    }
    // Hold on stop. When the hand stops, the game's camera still settles for ~90 ms (the look-ahead overshoot being
    // repaid, plus the game's own easing). The warp model cancels that only to within ~0.1-0.2 degrees, which shows
    // as a small wobble and a final click. So once the hand has been still for 20 ms the picture is held exactly
    // where it is (correction = held position - game camera - model warp) while the game's camera moves; when the
    // camera has settled (or after 150 ms, so automatic camera moves are never suppressed for long) the remaining
    // correction fades out smoothly.
    {
        static bool locked; static float d0Y, d0P, corrY, corrP, lastGY, lastGP; static double lastT, lockT, camMoveT;
        float gy, gp; yawPitchOf(g_camViG, gy, gp);
        double now = nowMs(), dt = std::clamp(now - lastT, 0.0, 50.0); lastT = now;
        if (!extra) { if (fabsf(wrapPi(gy - lastGY)) + fabsf(gp - lastGP) > XMConvertToRadians(0.005f)) camMoveT = now; lastGY = gy; lastGP = gp; }
        bool still;
        { std::lock_guard<std::mutex> lk(g_mouseMx); still = mouseStillFor(now, 20.0); }
        if (!S.holdOnStop) still = false;
        if (still) {
            if (!locked) { locked = true; lockT = now; d0Y = gy + yaw + corrY; d0P = gp + pitch + corrP; }   // what is on screen now
            if (now - camMoveT < 40.0 && now - lockT < 150.0) { corrY = wrapPi(d0Y - gy) - yaw; corrP = (d0P - gp) - pitch; }
            else { float f = expf(-(float)dt / 60.f); corrY *= f; corrP *= f; }
        } else {
            locked = false;
            float f = expf(-(float)dt / 30.f); corrY *= f; corrP *= f;
        }
        yaw += corrY; pitch += corrP;
    }
    yawDeg = XMConvertToDegrees(yaw - g_daFrameYaw); pitchDeg = XMConvertToDegrees(pitch - g_daFramePitch);   // the warp itself
    XMFLOAT4X4 Vi(g_camViG), V(g_camV);   // target from the game's camera; drawn view as drawn (turned)
    XMFLOAT3 c(Vi._41, Vi._42, Vi._43);
    XMMATRIX Vr = XMMatrixTranslation(c.x, c.y, c.z) * XMLoadFloat4x4(&V);           // rebased world->view
    XMMATRIX Rr = XMLoadFloat4x4(&Vi); Rr.r[3] = XMVectorSet(0, 0, 0, 1);            // camera rotation (rows = axes)
    XMVECTOR q = orbitPivotQ();
    XMVECTOR pivotW = XMVector3TransformNormal(q, Rr);
    // pitch about the camera's own x axis, yaw about world up (+y)
    XMMATRIX Rt = XMMatrixRotationX(pitch) * Rr * XMMatrixRotationY(yaw);
    XMVECTOR ct = pivotW - XMVector3TransformNormal(q, Rt);
    XMMATRIX Ct = Rt; Ct.r[3] = XMVectorSetW(ct, 1);
    XMMATRIX Vt = XMMatrixInverse(nullptr, Ct);
    XMStoreFloat4x4((XMFLOAT4X4*)outTV, Vt);
    XMStoreFloat4x4((XMFLOAT4X4*)outRV, Vr);
    return true;
}

// ============================================================ capture (inside the game's frame)
static void captureSceneAndDepth() {
    g_captured = true;
    if (!ensureSized()) return;
    g_ctx->CopyResource(g_hudless, g_bb);
    // depth -> R32F through a compute shader (the runtime cannot read the game's D32S8 typeless format)
    if (g_depthRes && g_csDepth) {
        if (g_depthSRVRes != g_depthRes) {
            rel(g_depthSRV);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{}; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
            D3D11_TEXTURE2D_DESC dd; ((ID3D11Texture2D*)g_depthRes)->GetDesc(&dd);
            sd.Format = dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS
                      : dd.Format == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : DXGI_FORMAT_R32_FLOAT;
            if (FAILED(g_dev->CreateShaderResourceView(g_depthRes, &sd, &g_depthSRV))) logf("depth SRV failed (fmt %u)", dd.Format);
            rel(g_stencilSRV);
            if (dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS) {
                D3D11_SHADER_RESOURCE_VIEW_DESC ss = sd; ss.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
                if (FAILED(g_dev->CreateShaderResourceView(g_depthRes, &ss, &g_stencilSRV))) logf("stencil SRV failed");
            }
            g_depthSRVRes = g_depthRes;
        }
        if (g_depthSRV) {
            ID3D11ComputeShader* cs; ID3D11ClassInstance* ci[256]; UINT nci = 256;
            g_ctx->CSGetShader(&cs, ci, &nci);
            ID3D11ShaderResourceView* srv; g_ctx->CSGetShaderResources(0, 1, &srv);
            ID3D11UnorderedAccessView* uav; g_ctx->CSGetUnorderedAccessViews(0, 1, &uav);
            g_ctx->CSSetShader(g_csDepth, nullptr, 0);
            g_ctx->CSSetShaderResources(0, 1, &g_depthSRV);
            g_ctx->CSSetUnorderedAccessViews(0, 1, &g_depthUAV, nullptr);
            g_ctx->Dispatch((g_w + 7) / 8, (g_h + 7) / 8, 1);
            if (g_stencilSRV && g_csStencil && g_stencilUAV) {   // stencil is cleared right after this point: keep a copy
                g_ctx->CSSetShader(g_csStencil, nullptr, 0);
                g_ctx->CSSetShaderResources(0, 1, &g_stencilSRV);
                g_ctx->CSSetUnorderedAccessViews(0, 1, &g_stencilUAV, nullptr);
                g_ctx->Dispatch((g_w + 7) / 8, (g_h + 7) / 8, 1);
            }
            ID3D11UnorderedAccessView* nu = nullptr; g_ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
            g_ctx->CSSetShader(cs, ci, nci);
            g_ctx->CSSetShaderResources(0, 1, &srv);
            UINT keep = (UINT)-1; g_ctx->CSSetUnorderedAccessViews(0, 1, &uav, &keep);
            rel(cs); rel(srv); rel(uav); for (UINT i = 0; i < nci; i++) rel(ci[i]);
        }
    }
}

// ============================================================ context hooks
using PFN_OMSetRT = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using PFN_Draw = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using PFN_DrawIndexed = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using PFN_DrawIndexedInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using PFN_DrawInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using PFN_Map = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using PFN_Unmap = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
static PFN_OMSetRT oOMSetRT; static PFN_Draw oDraw; static PFN_DrawIndexed oDrawIndexed;
static PFN_DrawIndexedInstanced oDrawIndexedInstanced; static PFN_DrawInstanced oDrawInstanced; static PFN_Map oMap; static PFN_Unmap oUnmap;

static bool g_ourCalls;   // true while the mod itself draws/binds (overlay, warp passes): not the game's frame
static void STDMETHODCALLTYPE hkOMSetRT(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv) {
    if (c == g_ctx && !g_ourCalls) {
        ID3D11Resource* rt0 = nullptr;
        if (n && rtv && rtv[0]) { rtv[0]->GetResource(&rt0); rt0->Release(); }
        // SMAA's last pass draws the finished scene into the backbuffer; the next binding (backbuffer + depth) is the UI.
        if (!g_captured && g_prevRT0 && g_prevRT0 == g_bb && g_drawsSinceBind > 0 && g_haveCam) {
            if (dsv) { ID3D11Resource* d; dsv->GetResource(&d); d->Release(); g_depthRes = d; }
            captureSceneAndDepth();
        }
        g_prevRT0 = rt0; g_drawsSinceBind = 0;
        g_bbBound = rt0 && rt0 == g_bb;
    }
    oOMSetRT(c, n, rtv, dsv);
}
static inline void countDraw(ID3D11DeviceContext* c) { if (c == g_ctx && !g_ourCalls) { g_drawsSinceBind++; if (g_captured && g_bbBound) g_uiDraws++; } }
static void STDMETHODCALLTYPE hkDraw(ID3D11DeviceContext* c, UINT a, UINT b) { countDraw(c); oDraw(c, a, b); }
static void STDMETHODCALLTYPE hkDrawIndexed(ID3D11DeviceContext* c, UINT a, UINT b, INT d) { countDraw(c); oDrawIndexed(c, a, b, d); }
static void STDMETHODCALLTYPE hkDrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f) { countDraw(c); oDrawIndexedInstanced(c, a, b, d, e, f); }
static void STDMETHODCALLTYPE hkDrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e) { countDraw(c); oDrawInstanced(c, a, b, d, e); }

// ---- constant-buffer survey (diagnostics): which of the game's constant buffers carry the camera, and where.
// Started by a file JC3Reflex2_cbsurvey.txt next to the game; covers one whole frame, written to JC3Reflex2_cbsurvey.log.
static int g_surveyState;            // 0 off, 1 armed (starts at the next frame), 2 running this frame
static FILE* g_surveyLog; static int g_surveyN;
struct SurveyVec { float v[4]; char name[24]; };
static std::vector<SurveyVec> g_surveyVecs;
static void surveyPrepare() {
    g_surveyVecs.clear();
    XMMATRIX P = XMLoadFloat4x4((XMFLOAT4X4*)g_camP), V = XMLoadFloat4x4((XMFLOAT4X4*)g_camV), Vi = XMLoadFloat4x4((XMFLOAT4X4*)g_camVi);
    struct M { XMMATRIX m; const char* n; } ms[] = {{P, "P"}, {V, "V"}, {Vi, "Vi"}, {V * P, "VP"}, {P * V, "PV"},
        {XMMatrixInverse(nullptr, V * P), "invVP"}, {XMMatrixInverse(nullptr, P * V), "invPV"}, {XMMatrixInverse(nullptr, P), "invP"}};
    for (auto& m : ms) for (int tr = 0; tr < 2; tr++) {
        XMFLOAT4X4 f; XMStoreFloat4x4(&f, tr ? XMMatrixTranspose(m.m) : m.m);
        for (int r = 0; r < 4; r++) {
            SurveyVec sv; memcpy(sv.v, &f.m[r][0], 16);
            float n2 = sv.v[0] * sv.v[0] + sv.v[1] * sv.v[1] + sv.v[2] * sv.v[2] + sv.v[3] * sv.v[3];
            int nz = 0; for (float x : sv.v) if (fabsf(x) > 1e-3f) nz++;
            if (n2 < 1e-4f || nz < 2) continue;   // a bare axis or zero row says nothing
            snprintf(sv.name, sizeof sv.name, "%s %s%d", m.n, tr ? "col" : "row", r);
            g_surveyVecs.push_back(sv);
        }
    }
    SurveyVec pos{}; memcpy(pos.v, &g_camVi[12], 12); pos.v[3] = NAN; strcpy(pos.name, "camera pos");
    g_surveyVecs.push_back(pos);
}
static void surveyBuffer(ID3D11Resource* r, const void* data, UINT bytes, const char* how) {
    if (g_surveyState != 2 || !g_surveyLog || !data) return;
    const float* f = (const float*)data; UINT n = bytes / 4;
    g_surveyN++;
    std::string hits;
    for (UINT j = 0; j + 3 <= n; j++)
        for (auto& sv : g_surveyVecs) {
            int len = std::isnan(sv.v[3]) ? 3 : 4; if (j + len > n) continue;
            bool ok = true;
            for (int k = 0; k < len && ok; k++) { float a = f[j + k], b = sv.v[k]; ok = fabsf(a - b) <= 1e-4f + 2e-3f * fabsf(b); }
            if (ok) { char t[64]; snprintf(t, 64, " [%u: %s]", j * 4, sv.name); hits += t; }
        }
    D3D11_BUFFER_DESC d{}; ((ID3D11Buffer*)r)->GetDesc(&d);
    if (!hits.empty()) fprintf(g_surveyLog, "#%d %s buffer %p size %u%s%s\n", g_surveyN, how, (void*)r, d.ByteWidth, r == g_camCB ? " (camera CB)" : "", hits.c_str());
}
static void surveyFrameBoundary() {   // called once per present
    if (g_surveyState == 2) { fprintf(g_surveyLog, "end of frame: %d constant-buffer writes searched\n", g_surveyN); fclose(g_surveyLog); g_surveyLog = nullptr; g_surveyState = 0; logf("constant-buffer survey written"); }
    if (g_surveyState == 1 && g_haveCam) {
        g_surveyLog = _wfopen((g_dir + L"JC3Reflex2_cbsurvey.log").c_str(), L"w");
        if (g_surveyLog) {
            surveyPrepare(); g_surveyN = 0; g_surveyState = 2;
            fprintf(g_surveyLog, "camera of the previous frame: pos %.3f %.3f %.3f\n", g_camVi[12], g_camVi[13], g_camVi[14]);
        } else g_surveyState = 0;
    }
    static double lastCheck; double t = nowMs();
    if (!g_surveyState && t - lastCheck > 500) {
        lastCheck = t; std::wstring f = g_dir + L"JC3Reflex2_cbsurvey.txt";
        if (GetFileAttributesW(f.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(f.c_str()); g_surveyState = 1; }
    }
}
using PFN_UpdateSubresource = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
static PFN_UpdateSubresource oUpdateSubresource;
static void STDMETHODCALLTYPE hkUpdateSubresource(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* data, UINT rp, UINT dp) {
    if (g_surveyState == 2 && c == g_ctx && !g_ourCalls && r && !box) {
        D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) { D3D11_BUFFER_DESC d; ((ID3D11Buffer*)r)->GetDesc(&d); if (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) surveyBuffer(r, data, d.ByteWidth, "UpdateSubresource"); }
    }
    oUpdateSubresource(c, r, sub, box, data, rp, dp);
}
static struct { ID3D11Resource* r; void* p; UINT bytes; } g_surveyMaps[64]; static int g_nSurveyMaps;
static HRESULT STDMETHODCALLTYPE hkMap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP t, UINT fl, D3D11_MAPPED_SUBRESOURCE* m) {
    HRESULT hr = oMap(c, r, sub, t, fl, m);
    if (g_surveyState == 2 && SUCCEEDED(hr) && m && c == g_ctx && !g_ourCalls && t == D3D11_MAP_WRITE_DISCARD && g_nSurveyMaps < 64) {
        D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) { D3D11_BUFFER_DESC d; ((ID3D11Buffer*)r)->GetDesc(&d); if (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) g_surveyMaps[g_nSurveyMaps++] = {r, m->pData, d.ByteWidth}; }
    }
    if (SUCCEEDED(hr) && m && c == g_ctx && !g_haveCam && t == D3D11_MAP_WRITE_DISCARD) {
        bool cand = r == g_camCB;
        if (!cand && !g_camCB) {
            D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) { D3D11_BUFFER_DESC d; ((ID3D11Buffer*)r)->GetDesc(&d); cand = d.ByteWidth == 256 && (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER); }
        }
        if (cand && g_nMaps < 8) g_maps[g_nMaps++] = {r, m->pData};
    }
    return hr;
}
static bool looksLikeCamera(const float* f) {
    const float* P = f; const float* V = f + 16; const float* Vi = f + 32;
    if (!(P[0] > 0.1f && P[5] > 0.1f && P[1] == 0 && P[3] == 0 && P[4] == 0 && P[7] == 0 && P[11] == -1.f && P[15] == 0 && P[14] > 0)) return false;
    if (fabsf(V[3]) > 1e-4f || fabsf(V[7]) > 1e-4f || fabsf(V[11]) > 1e-4f || fabsf(V[15] - 1) > 1e-4f || fabsf(Vi[15] - 1) > 1e-4f) return false;
    float r0 = V[0] * V[0] + V[1] * V[1] + V[2] * V[2];
    if (fabsf(r0 - 1) > 1e-2f) return false;
    if (g_w && g_h) { float aspect = P[5] / P[0], want = float(g_w) / float(g_h); if (fabsf(aspect / want - 1) > 0.02f) return false; }
    return true;
}
static void STDMETHODCALLTYPE hkUnmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    if (g_surveyState == 2 && c == g_ctx)
        for (int i = 0; i < g_nSurveyMaps; i++) if (g_surveyMaps[i].r == r) { surveyBuffer(r, g_surveyMaps[i].p, g_surveyMaps[i].bytes, "Map"); g_surveyMaps[i] = g_surveyMaps[--g_nSurveyMaps]; break; }
    if (c == g_ctx && g_nMaps) {
        for (int i = 0; i < g_nMaps; i++)
            if (g_maps[i].r == r) {
                const float* f = (const float*)g_maps[i].p;
                if (!g_haveCam && looksLikeCamera(f)) {
                    memcpy(g_camP, f, 64); memcpy(g_camV, f + 16, 64); memcpy(g_camVi, f + 32, 64);
                    g_haveCam = true;
                    if (S.discovery) discoveryCameraStack();
                    if (g_camCB != r) { g_camCB = (ID3D11Buffer*)r; logf("camera constant buffer found: %p", (void*)r); }
                }
                g_maps[i] = g_maps[--g_nMaps];
                break;
            }
    }
    oUnmap(c, r, sub);
}

// ============================================================ our hotkeys are hidden from the game
// The game (or a mod's key bindings) must not also act on the F-keys this mod uses. We read them with
// GetAsyncKeyState, and remove them from every path the game could see them through.
static std::vector<int> ourKeys() {
    return {S.keyWarp, S.keyOverlay, S.keyReflex, S.keyDetails, S.keyTelemetry, S.keyFpsCap, S.keyStrength, S.keyLookAhead, S.keyInpaint};
}
static bool isOurVK(WPARAM vk) { for (int k : ourKeys()) if ((WPARAM)k == vk) return true; return false; }
static bool isOurDIK(DWORD dik) { for (int vk : ourKeys()) if (MapVirtualKeyW(vk, MAPVK_VK_TO_VSC) == dik) return true; return false; }
using PFN_GetDeviceData = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8A*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
static PFN_GetDeviceData oGetDeviceData;
static std::atomic<int> g_injBufPhase;   // scripted key, buffered reads: 1 press pending, 2 release pending
static std::atomic<int> g_injKeyBuf; static std::atomic<double> g_injUntilBuf;
static HRESULT STDMETHODCALLTYPE hkGetDeviceData(IDirectInputDevice8A* d, DWORD cb, LPDIDEVICEOBJECTDATA od, LPDWORD n, DWORD fl) {
    DWORD cap = n ? *n : 0;
    HRESULT hr = oGetDeviceData(d, cb, od, n, fl);
    if (d == g_keyboard && od && n && !(fl & DIGDD_PEEK) && cb >= sizeof(DIDEVICEOBJECTDATA) && g_injBufPhase) {
        static bool logged; if (!logged) { logged = true; logf("game reads the keyboard with DirectInput GetDeviceData"); }
        int ph = g_injBufPhase;
        if (FAILED(hr)) *n = 0;
        if (*n < cap && (ph == 1 || nowMs() > g_injUntilBuf)) {
            auto* e = (DIDEVICEOBJECTDATA*)((BYTE*)od + *n * cb); memset(e, 0, cb);
            e->dwOfs = (DWORD)g_injKeyBuf.load(); e->dwData = ph == 1 ? 0x80 : 0; e->dwTimeStamp = GetTickCount(); e->dwSequence = GetTickCount();
            (*n)++; hr = DI_OK; g_injBufPhase = ph == 1 ? 2 : 0;
        }
    }
    if (d == g_keyboard && SUCCEEDED(hr) && od && n && *n && S.blockKeysFromGame && !(fl & DIGDD_PEEK)) {
        static bool logged; if (!logged) { logged = true; logf("game reads the keyboard with DirectInput GetDeviceData"); }
        DWORD w = 0;
        for (DWORD i = 0; i < *n; i++) {
            auto* e = (DIDEVICEOBJECTDATA*)((BYTE*)od + i * cb);
            if (isOurDIK(e->dwOfs)) continue;
            if (w != i) memcpy((BYTE*)od + w * cb, e, cb);
            w++;
        }
        *n = w;
    }
    return hr;
}
// JC3 reads keys with GetKeyState and inside its own PeekMessageA loop (not DirectInput), so both are filtered.
using PFN_GetKeyState = SHORT(WINAPI*)(int);
static PFN_GetKeyState oGetKeyState;
static SHORT WINAPI hkGetKeyState(int vk) {
    if (S.blockKeysFromGame && isOurVK((WPARAM)vk)) return 0;
    return oGetKeyState(vk);
}
static void scrubMsg(LPMSG m) {
    if (S.blockKeysFromGame && m && (m->message == WM_KEYDOWN || m->message == WM_KEYUP || m->message == WM_SYSKEYDOWN || m->message == WM_SYSKEYUP) && isOurVK(m->wParam)) {
        static bool logged; if (!logged) { logged = true; logf("game message loop sees key messages; our F-keys are removed"); }
        m->message = WM_NULL; m->wParam = 0; m->lParam = 0;
    }
}
using PFN_PeekMessageA = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
using PFN_GetMessageA = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT);
static PFN_PeekMessageA oPeekMessageA, oPeekMessageW; static PFN_GetMessageA oGetMessageA, oGetMessageW;
static BOOL WINAPI hkPeekMessageA(LPMSG m, HWND h, UINT a, UINT b, UINT r) { BOOL ok = oPeekMessageA(m, h, a, b, r); if (ok) scrubMsg(m); return ok; }
static BOOL WINAPI hkPeekMessageW(LPMSG m, HWND h, UINT a, UINT b, UINT r) { BOOL ok = oPeekMessageW(m, h, a, b, r); if (ok) scrubMsg(m); return ok; }
static BOOL WINAPI hkGetMessageA(LPMSG m, HWND h, UINT a, UINT b) { BOOL ok = oGetMessageA(m, h, a, b); if (ok > 0) scrubMsg(m); return ok; }
static BOOL WINAPI hkGetMessageW(LPMSG m, HWND h, UINT a, UINT b) { BOOL ok = oGetMessageW(m, h, a, b); if (ok > 0) scrubMsg(m); return ok; }
static WNDPROC g_origWndProc; static HWND g_hwnd;
static LRESULT CALLBACK hkWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (S.blockKeysFromGame && (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) && isOurVK(wp)) {
        static bool logged; if (!logged) { logged = true; logf("game window receives key messages; our F-keys are filtered"); }
        return 0;
    }
    return CallWindowProcW(g_origWndProc, h, msg, wp, lp);
}

// ============================================================ mouse (DirectInput)
// Mouse accounting. Every count read from the device (by the game's poll or by us at Present) goes into
// g_actual*; everything handed to the game goes into g_consumed* ("given"). Nothing is lost or invented over time:
// the game always ends up with exactly the counts the mouse produced.
//
// Look-ahead (predictive rendering): at each 30 Hz poll the game is also handed the movement predicted for the
// next poll interval (recent mouse velocity x interval). The game then renders a camera that is already turned
// toward where the hand is going, so Frame Warp only has to correct the prediction error. Any over- or
// under-prediction is repaid at the next poll.
static long long g_actualX, g_actualY;
static struct { double t; long long x, y; } g_vel[64]; static int g_velHead, g_velCount;
static double g_lastCamT, g_pollIntervalMs = 33.3, g_prevPollT;
static float g_lastPredX, g_lastPredY;
// Self-tuning look-ahead lead. The rendered camera should sit on the hand on average (ahead as often as behind),
// so the warp's uncovered areas alternate between both sides of the screen and stay small, instead of always
// tearing the edge being turned toward. The residual lag is measured from the warp itself while turning.
// g_extraLeadMs (declared with the settings) starts at ~8-9 ms beyond one poll interval, measured on real play
static double g_leadNum, g_leadDen, g_leadT0; static float g_leadResidualMs;
static void pushVel(double t) {
    g_vel[g_velHead] = {t, g_actualX, g_actualY}; g_velHead = (g_velHead + 1) % 64; if (g_velCount < 64) g_velCount++;
}
static void velocity(double t, double winMs, double& vx, double& vy) {  // counts per ms over the last winMs
    vx = vy = 0;
    if (g_velCount < 2) return;
    int newest = (g_velHead + 63) % 64, idx = newest;
    for (int n = 1; n < g_velCount; n++) {
        int j = (newest - n + 64) % 64;
        idx = j;
        if (t - g_vel[j].t >= winMs) break;
    }
    double dt = t - g_vel[idx].t;
    if (dt < 1) return;
    vx = double(g_actualX - g_vel[idx].x) / dt; vy = double(g_actualY - g_vel[idx].y) / dt;
}
// Hand position at time t from a least-squares line through the last ~12 ms of mouse samples. The raw per-frame read
// carries sampling noise (how many of the mouse's 1 kHz reports land in each ~5 ms frame varies), which the warp would
// otherwise show as shake; a line fit removes it without lagging a steady turn. Caller holds g_mouseMx.
static void handAt(double t, double winMs, double& hx, double& hy) {
    hx = (double)g_actualX; hy = (double)g_actualY;
    int newest = (g_velHead + 63) % 64, n = 0;
    double st = 0, sx = 0, sy = 0, stt = 0, stx = 0, sty = 0;
    double minX = 1e300, maxX = -1e300, minY = 1e300, maxY = -1e300;
    for (int k = 0; k < g_velCount; k++) {
        int j = (newest - k + 64) % 64;
        double dt = g_vel[j].t - t;
        if (dt < -winMs) break;
        double x = (double)g_vel[j].x, y = (double)g_vel[j].y;
        st += dt; sx += x; sy += y; stt += dt * dt; stx += dt * x; sty += dt * y; n++;
        minX = std::min(minX, x); maxX = std::max(maxX, x); minY = std::min(minY, y); maxY = std::max(maxY, y);
    }
    if (n < 3) return;
    double den = n * stt - st * st;
    if (fabs(den) < 1e-9) return;
    double bx = (n * stx - st * sx) / den, by = (n * sty - st * sy) / den;
    hx = (sx - bx * st) / n; hy = (sy - by * st) / n;   // intercept = value at t
    // a line through "moving, then stopped" samples runs past the stop: keep the estimate within the samples' range
    hx = std::clamp(hx, minX, maxX); hy = std::clamp(hy, minY, maxY);
}
// true when the mouse produced no counts in the last `ms` (and there is history that old). Caller holds g_mouseMx.
static bool mouseStillFor(double t, double ms) {
    if (g_velCount < 2) return false;
    int newest = (g_velHead + 63) % 64;
    for (int k = 0; k < g_velCount; k++) {
        int j = (newest - k + 64) % 64;
        if (g_vel[j].t <= t - ms) return g_vel[j].x == g_actualX && g_vel[j].y == g_actualY;
    }
    return false;
}
// Hand position at time t, interpolated between recorded samples. Caller holds g_mouseMx.
static void handAtTime(double t, double& x, double& y) {
    x = (double)g_actualX; y = (double)g_actualY;
    int newest = (g_velHead + 63) % 64;
    if (g_velCount == 0 || t >= g_vel[newest].t) return;
    for (int k = 1; k < g_velCount; k++) {
        int j = (newest - k + 64) % 64, j1 = (j + 1) % 64;
        if (g_vel[j].t <= t) {
            double span = g_vel[j1].t - g_vel[j].t, f = span > 1e-6 ? (t - g_vel[j].t) / span : 1.0;
            x = g_vel[j].x + (g_vel[j1].x - g_vel[j].x) * f; y = g_vel[j].y + (g_vel[j1].y - g_vel[j].y) * f;
            return;
        }
    }
    int oldest = (newest - g_velCount + 1 + 64) % 64; x = (double)g_vel[oldest].x; y = (double)g_vel[oldest].y;
}
static double handVel(double t, double win, int axis) {   // counts per ms over [t - win, t]
    double x0, y0, x1, y1; handAtTime(t - win, x0, y0); handAtTime(t, x1, y1);
    return axis == 0 ? (x1 - x0) / win : (y1 - y0) / win;
}
static void handSlope(double t, double win, double& vx, double& vy) {   // least-squares slope over 6 points
    double st = 0, sx = 0, sy = 0, stt = 0, stx = 0, sty = 0; const int n = 6;
    for (int i = 0; i < n; i++) {
        double ti = -win * i / (n - 1), x, y; handAtTime(t + ti, x, y);
        st += ti; sx += x; sy += y; stt += ti * ti; stx += ti * x; sty += ti * y;
    }
    double den = n * stt - st * st;
    vx = den > 1e-9 ? (n * stx - st * sx) / den : 0; vy = den > 1e-9 ? (n * sty - st * sy) / den : 0;
}
static bool g_daHookedEarly;   // set once the camera hand-over is hooked
static double g_daLeadMs = 25; static bool g_daHooked;
static std::atomic<int> g_daTurned, g_daMatched, g_daMissed;
static bool drawAheadWanted() { return S.drawAhead && S.lookAhead > 0 && S.warp && g_ngxReady && S.calibrated && nowMs() - g_lastCamT < 250; }
static bool lookAheadActive() {
    return !(S.drawAhead && g_daHookedEarly) && S.lookAhead > 0 && S.warp && g_ngxReady && S.calibrated && nowMs() - g_lastCamT < 250;
}
// ---- autotest: a scripted mouse, fed to the game's own mouse reads, so a run can be repeated and measured exactly.
// Started by a file JC3Reflex2_autotest.txt next to the game (its first line, if any: the FPS cap to use).
static double g_autoStart;                    // 0: off
static std::vector<float> g_autoX, g_autoY;   // scripted hand position in counts, one entry per ms
static double g_autoUsedX, g_autoUsedY;       // scripted counts already handed out
static const double kAutoLenMs = 10500;
static void autoBuild() {
    int n = int(kAutoLenMs) + 2; g_autoX.assign(n, 0); g_autoY.assign(n, 0);
    auto ramp = [](double t, double a, double b, double r) { return t < a || t >= b ? 0.0 : std::min(1.0, (t - a) / r); };
    double x = 0, y = 0;
    for (int i = 1; i < n; i++) {
        double t = i, vx = 0, vy = 0;   // counts per ms (1 count/ms is about 75 deg/s)
        vx += 1.2 * ramp(t, 1000, 2000, 150);                 // steady medium turn, then a hard stop
        vx += -2.4 * ramp(t, 2700, 3400, 80);                 // fast turn the other way...
        vx += 2.0 * ramp(t, 3400, 3700, 1);                   // ...reversed at once
        if (t >= 4500 && t < 7000) vx += 1.0 * sin(2 * 3.14159265 * (t - 4500) / 800.0);   // back and forth
        if (t >= 7000 && t < 8000) vx += 3.0 * (t - 7000) / 1000.0;                         // speeding up, then a stop
        if (t >= 8800 && t < 9800) { vx += 0.3; vy += 0.4; }  // slow diagonal
        x += vx; y += vy; g_autoX[i] = float(x); g_autoY[i] = float(y);
    }
}
static bool autoActive() { return g_autoStart > 0 && nowMs() - g_autoStart < kAutoLenMs; }
// Scripted counts since the last call (caller holds g_mouseMx).
static void autoTake(double t, long& dx, long& dy) {
    double el = std::clamp(t - g_autoStart, 0.0, kAutoLenMs);
    int i = int(el); double f = el - i;
    double px = g_autoX[i] + (g_autoX[i + 1] - g_autoX[i]) * f, py = g_autoY[i] + (g_autoY[i + 1] - g_autoY[i]) * f;
    dx = long(llround(px - g_autoUsedX)); dy = long(llround(py - g_autoUsedY));
    g_autoUsedX += dx; g_autoUsedY += dy;
}
// Scripted key presses (testing): JC3Reflex2_key.txt holding a DirectInput key code (decimal, or 0x hex), or
// "mouse" for the left button, is pressed for 150 ms through the game's own input reads.
static std::atomic<int> g_injKey{-1}; static std::atomic<double> g_injUntil{0};
static void injectKeyFrame() {
    static double lastCheck; double t = nowMs();
    if (t - lastCheck < 300) return; lastCheck = t;
    std::wstring f = g_dir + L"JC3Reflex2_key.txt";
    FILE* kf = _wfopen(f.c_str(), L"r"); if (!kf) return;
    char b[32] = {}; fgets(b, sizeof b, kf); fclose(kf); DeleteFileW(f.c_str());
    int k = strncmp(b, "mouse", 5) == 0 ? 0x100 : (int)strtol(b, nullptr, 0);
    if (k <= 0 || k > 0x100) return;
    g_injKey = k; g_injUntil = t + 150; if (k < 0x100) { g_injKeyBuf = k; g_injUntilBuf = t + 150; g_injBufPhase = 1; } logf("scripted key 0x%X", k);
}
static HRESULT STDMETHODCALLTYPE hkGetDeviceState(IDirectInputDevice8A* d, DWORD cb, LPVOID p) {
    HRESULT hr = oGetDeviceState(d, cb, p);
    if (g_injKey >= 0 && nowMs() < g_injUntil) {
        if (d == g_keyboard && cb >= 256 && g_injKey < 0x100) { if (FAILED(hr)) memset(p, 0, cb); ((BYTE*)p)[g_injKey] = 0x80; hr = DI_OK; }
        if (d == g_mouse && cb >= 16 && g_injKey == 0x100) { if (FAILED(hr)) memset(p, 0, cb); ((BYTE*)p)[12] = 0x80; hr = DI_OK; }
    }
    if (d == g_keyboard && SUCCEEDED(hr) && cb >= 256 && S.blockKeysFromGame) {
        static bool logged; if (!logged) { logged = true; logf("game reads the keyboard with DirectInput GetDeviceState"); }
        BYTE* k = (BYTE*)p; for (int vk : ourKeys()) { UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC); if (sc && sc < 256) k[sc] = 0; }
    }
    // (Loaded late, as a ReShade add-on can be: the game may have made its mouse before our hooks. Its mouse reads
    // are the only ones of DIMOUSESTATE / DIMOUSESTATE2 size.)
    if (!g_mouse && d != g_probeDev && SUCCEEDED(hr) && (cb == sizeof(DIMOUSESTATE) || cb == sizeof(DIMOUSESTATE2))) { g_mouse = d; logf("DirectInput mouse found by its reads"); }
    if (d == g_mouse && !t_ourRead && cb >= 12 && autoActive()) {   // the scripted mouse in place of the real one
        memset(p, 0, cb); hr = DI_OK;
        std::lock_guard<std::mutex> lk(g_mouseMx); long ax, ay; autoTake(nowMs(), ax, ay); ((LONG*)p)[0] = ax; ((LONG*)p)[1] = ay;
    }
    if (d != g_mouse || t_ourRead || FAILED(hr) || cb < 12) return hr;
    LONG* m = (LONG*)p;
    double t = nowMs();
    std::lock_guard<std::mutex> lk(g_mouseMx);
    g_actualX += m[0]; g_actualY += m[1];
    pushVel(t);
    if (g_prevPollT > 0) { double iv = t - g_prevPollT; if (iv > 5 && iv < 100) g_pollIntervalMs += (iv - g_pollIntervalMs) * 0.1; }
    g_prevPollT = t;
    double px = 0, py = 0;
    if (lookAheadActive()) {
        // Predictor chosen by replaying all recorded sessions through a fitted model of the game's camera response
        // (it turns each poll's counts over ~30 ms starting ~8 ms later): velocity = least-squares slope of the
        // hand over the last 12 ms, plus 0.75 x the acceleration term, over a fixed 38 ms lead. Against the previous
        // velocity x 48 ms this needs ~45% less warp on average and ~50% less at the 90th percentile.
        double L = S.lookAheadMs * S.lookAhead;
        double vx, vy; handSlope(t, 12.0, vx, vy);
        double ax = (handVel(t, 12.0, 0) - handVel(t - 12.0, 12.0, 0)) / 12.0, ay = (handVel(t, 12.0, 1) - handVel(t - 12.0, 12.0, 1)) / 12.0;
        px = std::clamp(vx * L + S.accelWeight * 0.5 * ax * L * L, -1500.0, 1500.0);
        py = std::clamp(vy * L + S.accelWeight * 0.5 * ay * L * L, -1500.0, 1500.0);
    }
    g_polls[g_pollHead] = {t, 0, 0}; // batch filled below
    g_lastPredX = float(px); g_lastPredY = float(py);
    long dx = long(g_actualX - g_consumedX + llround(px)), dy = long(g_actualY - g_consumedY + llround(py));
    m[0] = dx; m[1] = dy; m[2] += g_stashZ; g_stashZ = 0;
    g_consumedX += dx; g_consumedY += dy;
    g_pendX = long(g_actualX - g_consumedX); g_pendY = long(g_actualY - g_consumedY);  // negative after a prediction
    g_batchX = dx; g_batchY = dy; g_batchSeq++;
    g_polls[g_pollHead].bx = dx; g_polls[g_pollHead].by = dy; g_pollHead = (g_pollHead + 1) % 32; if (g_pollCount < 32) g_pollCount++;
    g_lastGamePoll = t;
    g_pollsThisSec++;
    if (t - g_pollSecStart > 1000) { g_pollRateHz = g_pollsThisSec * 1000.0 / (t - g_pollSecStart); g_pollsThisSec = 0; g_pollSecStart = t; }
    if (g_nvapi) marker(INPUT_SAMPLE, g_nvFrame);
    return hr;
}
// Reads the mouse now (at Present) so the warp knows about movement the game will only see at its next poll.
static void sampleMouseEarly() {
    if (!g_mouse || !oGetDeviceState) return;
    DIMOUSESTATE2 st{};
    t_ourRead = true;
    HRESULT hr = oGetDeviceState(g_mouse, sizeof(st), &st);
    t_ourRead = false;
    std::lock_guard<std::mutex> lk(g_mouseMx);
    if (autoActive()) { long ax, ay; autoTake(nowMs(), ax, ay); st.lX = ax; st.lY = ay; st.lZ = 0; }
    else if (FAILED(hr)) return;
    g_actualX += st.lX; g_actualY += st.lY; g_stashZ += st.lZ;
    g_pendX = long(g_actualX - g_consumedX); g_pendY = long(g_actualY - g_consumedY);
    pushVel(nowMs());
}
using PFN_DICreateDevice = HRESULT(STDMETHODCALLTYPE*)(IDirectInput8A*, REFGUID, LPDIRECTINPUTDEVICE8A*, LPUNKNOWN);
static PFN_DICreateDevice oDICreateDevice;
static HRESULT STDMETHODCALLTYPE hkDICreateDevice(IDirectInput8A* di, REFGUID g, LPDIRECTINPUTDEVICE8A* out, LPUNKNOWN u) {
    HRESULT hr = oDICreateDevice(di, g, out, u);
    if (SUCCEEDED(hr) && IsEqualGUID(g, GUID_SysKeyboard)) {
        g_keyboard = *out;
        if (!oGetDeviceState) MH_CreateHook(vfn(*out, 9), (void*)hkGetDeviceState, (void**)&oGetDeviceState);
        if (!oGetDeviceData) MH_CreateHook(vfn(*out, 10), (void*)hkGetDeviceData, (void**)&oGetDeviceData);
        MH_EnableHook(MH_ALL_HOOKS);
        logf("DirectInput keyboard hooked (our F-keys hidden from the game: %d)", S.blockKeysFromGame);
    }
    if (SUCCEEDED(hr) && IsEqualGUID(g, GUID_SysMouse)) {
        g_mouse = *out;
        if (!oGetDeviceState) MH_CreateHook(vfn(*out, 9), (void*)hkGetDeviceState, (void**)&oGetDeviceState);
        if (!oGetDeviceData) MH_CreateHook(vfn(*out, 10), (void*)hkGetDeviceData, (void**)&oGetDeviceData);
        MH_EnableHook(MH_ALL_HOOKS);
        logf("DirectInput mouse hooked");
    }
    return hr;
}
using PFN_DirectInput8Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
static PFN_DirectInput8Create oDirectInput8Create;
static HRESULT WINAPI hkDirectInput8Create(HINSTANCE h, DWORD v, REFIID r, LPVOID* o, LPUNKNOWN u) {
    HRESULT hr = oDirectInput8Create(h, v, r, o, u);
    static bool hooked;
    if (SUCCEEDED(hr) && !hooked) { hooked = true; MH_CreateHook(vfn((IUnknown*)*o, 3), (void*)hkDICreateDevice, (void**)&oDICreateDevice); MH_EnableHook(MH_ALL_HOOKS); }
    return hr;
}

// ============================================================ Reflex
// ---- display-rate warp: with an FPS cap below the monitor's refresh rate, the game spends most of each frame
// waiting in the frame limiter. That time is used to re-warp the last game frame to the newest mouse position and
// present it, so the camera moves at the display's rate (what Reflex 2 Frame Warp does for low frame rates).
static int g_displayHz; static int g_extraPresents, g_extraPerSec; static double g_extraSecT;
static int displayHz() {
    if (S.displayHz > 0) return S.displayHz;
    if (!g_displayHz) {
        g_displayHz = 60;
        DXGI_SWAP_CHAIN_DESC d{};
        if (g_sc && SUCCEEDED(g_sc->GetDesc(&d)) && d.OutputWindow) {
            MONITORINFOEXW mi{}; mi.cbSize = sizeof mi;
            if (GetMonitorInfoW(MonitorFromWindow(d.OutputWindow, MONITOR_DEFAULTTOPRIMARY), &mi)) {
                DEVMODEW dm{}; dm.dmSize = sizeof dm;
                if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) g_displayHz = (int)dm.dmDisplayFrequency;
            }
        }
        logf("display refresh %d Hz", g_displayHz);
    }
    return g_displayHz;
}
static bool displayWarpWanted() { return S.displayWarp && S.warp && g_ngxReady && S.fpsCap > 0 && displayHz() > S.fpsCap * 3 / 2; }
static void applyReflex() {
    static int capApplied = -1; static bool dwApplied;
    bool dw = displayWarpWanted();
    if (!g_nvapi || (g_reflexApplied == S.reflexMode && capApplied == S.fpsCap && dwApplied == dw)) return;
    dwApplied = dw;
    NV_SET_SLEEP_MODE_PARAMS p{}; p.version = NV_SET_SLEEP_MODE_PARAMS_VER1;
    p.bLowLatencyMode = S.reflexMode >= 1; p.bLowLatencyBoost = S.reflexMode >= 2; p.bUseMarkersToOptimize = S.reflexMode >= 1;
    // with Reflex on, the frame cap is done by Reflex's own sleep (lowest latency way to cap)
    // when display-rate warp is on, it paces the frames itself (Reflex's own limiter would just sleep the time away)
    p.minimumIntervalUs = (S.reflexMode >= 1 && S.fpsCap > 0 && !dw) ? 1000000u / (unsigned)S.fpsCap : 0;
    NvAPI_Status st = NvAPI_D3D_SetSleepMode(g_dev, &p);
    logf("Reflex sleep mode %d, cap %d fps -> status %d", S.reflexMode, S.fpsCap, st);
    g_reflexApplied = S.reflexMode; capApplied = S.fpsCap;
}
// Frame cap when Reflex is off: wait right after Present, before the game starts its next frame.
static void softwareLimiter() {
    static double next;
    if (S.fpsCap <= 0 || (g_nvapi && S.reflexMode >= 1) || displayWarpWanted()) { next = 0; return; }
    double interval = 1000.0 / S.fpsCap, t = nowMs();
    if (next <= 0 || t - next > interval * 4) next = t;
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    while ((t = nowMs()) < next) {
        double left = next - t;
        if (left > 1.5 && timer) {
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((left - 1.0) * 10000.0);
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE); WaitForSingleObject(timer, 100);
        } else YieldProcessor();
    }
    next += interval;
}
static void queryLatency() {
    if (!g_nvapi) return;
    static NV_LATENCY_RESULT_PARAMS res;
    memset(&res, 0, sizeof res); res.version = NV_LATENCY_RESULT_PARAMS_VER1;
    if (NvAPI_D3D_GetLatency(g_dev, &res) != NVAPI_OK) return;
    double sumR = 0, sumT = 0; int n = 0;
    for (auto& f : res.frameReport) {
        if (!f.frameID || !f.gpuRenderEndTime || !f.simStartTime || f.gpuRenderEndTime < f.simStartTime || f.gpuRenderEndTime < f.presentStartTime) continue;
        double r = double(f.gpuRenderEndTime - f.simStartTime) / 1000.0, tl = double(f.gpuRenderEndTime - f.presentStartTime) / 1000.0;
        if (r > 500) continue;
        sumR += r; sumT += tl; n++;
    }
    if (n) { g_latRender = float(sumR / n); g_latGpuTail = float(sumT / n); }
}

// ============================================================ overlay
static void drawOverlay() {
    if (!g_imgui) {
        IMGUI_CHECKVERSION(); ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO(); io.IniFilename = nullptr; io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange;
        ImGui::StyleColorsDark();
        ImGui_ImplDX11_Init(g_dev, g_ctx);
        g_imgui = true;
    }
    if (!S.overlay || !g_bbRTV) return;
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)g_w, (float)g_h);
    io.DeltaTime = std::max(g_frameMs, 0.1f) / 1000.f;
    io.FontGlobalScale = S.overlayScale * std::max(1.f, g_h / 1080.f);
    ImGui_ImplDX11_NewFrame();
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(12, 12), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin("##jc3r2", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    ImVec4 good(0.45f, 1.f, 0.45f, 1), warn(1.f, 0.8f, 0.3f, 1), off(0.7f, 0.7f, 0.7f, 1);
    if (nowMs() - g_extraSecT > 1000) { g_extraPerSec = g_extraPresents; g_extraPresents = 0; g_extraSecT = nowMs(); }
    if (g_extraPerSec > 0) ImGui::Text("%.0f FPS  %.2f ms   display %.0f fps (warped)", g_fps, g_frameMs, g_fps + g_extraPerSec);
    else ImGui::Text("%.0f FPS  %.2f ms", g_fps, g_frameMs);
    float camLat = S.warp && g_warpedThisFrame ? g_camAgeWarp : g_camAgeGame;
    ImGui::Text("Render latency  %.1f ms", g_latRender);
    ImGui::TextColored(S.warp && g_warpedThisFrame ? good : off, "Camera latency  %.1f ms", camLat + 0.f);
    if (S.warp) {
        if (!g_ngxReady) ImGui::TextColored(warn, "Frame Warp: %s", g_ngxStatus.c_str());
        else if (!S.calibrated) ImGui::TextColored(warn, "Frame Warp: calibrating - turn the camera with the mouse");
        else ImGui::TextColored(g_warpedThisFrame ? good : off, "Frame Warp ON%s", g_warpedThisFrame ? "" : " (idle)");
    } else ImGui::TextColored(off, "Frame Warp OFF");
    static const char* rm[] = {"OFF", "ON", "ON + Boost"};
    ImGui::TextColored(S.reflexMode ? good : off, "Reflex Low Latency %s", g_nvapi ? rm[std::clamp(S.reflexMode, 0, 2)] : "unavailable");
    ImGui::TextColored(S.inpaint && g_inpaintedThisFrame ? good : off, "Hole in-paint %s%s", S.inpaint ? (g_inpaintedThisFrame ? "ON" : "standby") : "OFF", g_histUsedThisFrame ? " + prior-frame fill" : "");
    ImGui::TextColored(lookAheadActive() ? good : off, "Look-ahead %s", lookAheadActive() ? "ON" : S.lookAhead > 0 ? "standby" : "OFF");
    if (S.fpsCap > 0) ImGui::Text("FPS cap %d (%s)", S.fpsCap, g_nvapi && S.reflexMode ? "Reflex" : "limiter");
    else ImGui::TextColored(off, "FPS cap off");
    if (S.details) {
        ImGui::Separator();
        ImGui::Text("Game mouse polling   %.0f Hz", g_pollRateHz);
        ImGui::Text("Camera age, game     %.1f ms", g_camAgeGame);
        ImGui::Text("Camera age, warped   %.1f ms", g_camAgeWarp);
        ImGui::Text("GPU tail after Present %.1f ms", g_latGpuTail);
        ImGui::Text("Warp this frame  yaw %+.2f  pitch %+.2f deg", g_lastWarpYawDeg, g_lastWarpPitchDeg);
        ImGui::Text("Strength %.0f%% (forward limit %.1f deg)   limit %.0f deg   character mask %s", S.strength * 100, S.maxWarpDeg * S.strength, S.maxWarpDeg, !S.characterMask ? "off" : g_maskFromStencil ? "on (exact, stencil)" : "on (approximate)");
        if (S.drawAhead && g_daHooked) ImGui::Text("Draw-ahead %s  lead %.1f ms, this frame %+.2f / %+.2f deg, matched %d missed %d%s", drawAheadWanted() ? "active" : "standby", g_daLeadMs, XMConvertToDegrees(g_daFrameYaw), XMConvertToDegrees(g_daFramePitch), g_daMatched.load(), g_daMissed.load(), autoActive() ? "   AUTOTEST RUNNING" : "");
        else ImGui::Text("Look-ahead %s  lead %.0f ms, accel %.2f%s", lookAheadActive() ? "active" : S.lookAhead > 0 ? "standby" : "off", S.lookAheadMs * S.lookAhead, S.accelWeight, autoActive() ? "   AUTOTEST RUNNING" : "");
        ImGui::Text("Sensitivity  %.3g / %.3g mdeg per count", XMConvertToDegrees(S.yawPerCount) * 1000, XMConvertToDegrees(S.pitchPerCount) * 1000);
        if (S.pivotDistance > 0) ImGui::Text("Orbit pivot  %.1f m ahead (manual)", S.pivotDistance);
        else ImGui::Text("Orbit pivot  (%.2f, %.2f, %.2f) m (auto), player measured at %.1f m", g_pivotQ.x, g_pivotQ.y, -g_pivotQ.z, nowMs() - g_playerDistT < 250 ? g_playerDist : 0.f);
        ImGui::Text("UI draws %d   camera %s", g_uiDraws, g_haveCam ? "found" : "missing");
        if (g_tele) ImGui::TextColored(warn, "Recording telemetry...");
        ImGui::Separator();
        ImGui::TextColored(off, "F8 Frame Warp  F3 look-ahead  F4 in-paint  F11 strength  F6 Reflex  F9 FPS cap  F7 overlay  F5 details  F10 telemetry");
    }
    ImGui::End();
    ImGui::Render();
    g_ctx->OMSetRenderTargets(1, &g_bbRTV, nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)g_w, (float)g_h, 0, 1}; g_ctx->RSSetViewports(1, &vp);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

// ============================================================ present
static void buildCharacterMask() {
    g_maskUsed = false;
    if (!S.characterMask || !g_csMask || !g_maskUAV || !g_depthFSRV || !g_maskCB) return;
    // pivot in view space -> screen
    XMVECTOR q = S.pivotDistance > 0 ? XMVectorSet(0, 0, -S.pivotDistance, 1) : XMVectorSet(g_pivotQ.x, g_pivotQ.y, g_pivotQ.z, 1);
    XMVECTOR clip = XMVector4Transform(q, XMLoadFloat4x4((XMFLOAT4X4*)g_camP));
    float w = XMVectorGetW(clip); if (w <= 0.01f) return;
    float pivotZ = -XMVectorGetZ(q);
    struct { float pu, pv, ru, rv, nearZ, maxZ, sw, sh, useSt, minZ, a, b, grow, p0, p1, p2; } c;
    bool st = S.stencilMask && g_stencilSRV && g_stencilTex;
    c.pu = (XMVectorGetX(clip) / w) * 0.5f + 0.5f;
    c.pv = 0.5f - (XMVectorGetY(clip) / w) * 0.5f;
    // With the stencil, an area on screen only SEEDS the connected fill: centred where the player was found last frame
    // (tracked centroid), or where the orbit pivot projects; any distance up to 30 m (parachute and vehicle cameras sit
    // far back). Without the stencil, a tight ellipse at the pivot depth is the whole mask.
    bool tracked = st && g_trackT > 0 && nowMs() - g_trackT < 300;
    if (tracked) { c.pu = g_trackU; c.pv = g_trackV; }
    if (st) { c.ru = 0.06f; c.rv = 0.15f; c.maxZ = 30.f; }
    else { c.ru = 0.45f * g_camP[0] / pivotZ * 0.5f; c.rv = 1.2f * g_camP[5] / pivotZ * 0.5f; c.maxZ = pivotZ + 1.0f; }
    c.nearZ = g_camP[14]; c.sw = (float)g_w; c.sh = (float)g_h;
    UINT bw = (g_w + 3) / 4, bh = (g_h + 3) / 4;
    c.useSt = st ? 1.f : 0.f; c.minZ = 0.25f; c.a = (float)bw; c.b = (float)bh; c.grow = S.maskGrowPx; c.p0 = c.p1 = c.p2 = 0;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_ctx->Map(g_maskCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    memcpy(m.pData, &c, sizeof c); g_ctx->Unmap(g_maskCB, 0);
    g_ctx->CSSetConstantBuffers(0, 1, &g_maskCB);
    ID3D11ShaderResourceView* srvs[2] = {g_depthFSRV, st ? g_stencilTexSRV : nullptr};
    g_ctx->CSSetShaderResources(0, 2, srvs);
    if (st && g_csBlockInit && g_csBlockGrow && g_csSeedNear && g_csBlockStats && g_blockZUAV && g_seedZUAV) {
        UINT zero[4] = {}; g_ctx->ClearUnorderedAccessViewUint(g_seedZUAV, zero);
        ID3D11UnorderedAccessView* bu[4] = {nullptr, g_blockZUAV, g_blockLUAV, g_seedZUAV};
        g_ctx->CSSetUnorderedAccessViews(0, 4, bu, nullptr);
        g_ctx->CSSetShader(g_csSeedNear, nullptr, 0);           // nearest tagged object in the seed area
        g_ctx->Dispatch((bw + 7) / 8, (bh + 7) / 8, 1);
        g_ctx->CSSetShader(g_csBlockInit, nullptr, 0);          // seed = it and whatever is within 1.2 m of it
        g_ctx->Dispatch((bw + 7) / 8, (bh + 7) / 8, 1);
        g_ctx->CSSetShader(g_csBlockGrow, nullptr, 0);
        for (int i = 0; i < 24; i++) g_ctx->Dispatch((bw + 31) / 32, (bh + 31) / 32, 1);   // up to ~24 tiles of reach
        ID3D11UnorderedAccessView* nu4[4] = {};
        g_ctx->CSSetUnorderedAccessViews(0, 4, nu4, nullptr);
        ID3D11ShaderResourceView* bs[2] = {g_blockZSRV, g_blockLSRV};
        g_ctx->CSSetShaderResources(2, 2, bs);
        ID3D11UnorderedAccessView* tu[4] = {nullptr, nullptr, nullptr, g_seedZUAV};
        g_ctx->CSSetUnorderedAccessViews(0, 4, tu, nullptr);
        g_ctx->CSSetShader(g_csBlockStats, nullptr, 0);         // centroid of the player, to track the seed
        g_ctx->Dispatch((bw + 7) / 8, (bh + 7) / 8, 1);
        g_ctx->CSSetUnorderedAccessViews(0, 4, nu4, nullptr);
        // read back the values of two frames ago (no stall), then queue this frame's
        if (g_seedStage[0]) {
            int rd = (g_seedFrame + 1) % 3;
            D3D11_MAPPED_SUBRESOURCE sm;
            if (g_seedFrame >= 2 && SUCCEEDED(g_ctx->Map(g_seedStage[rd], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &sm))) {
                uint32_t v[4]; memcpy(v, sm.pData, 16); g_ctx->Unmap(g_seedStage[rd], 0);
                float zf; memcpy(&zf, &v[0], 4);
                float z = v[0] ? 1000.f - zf : 0.f;
                if (z > 0.3f && z < 30.f) {
                    float d = z + 0.35f;   // nearest body surface -> body centre
                    g_playerDist = g_playerDistT > 0 && nowMs() - g_playerDistT < 200 ? g_playerDist + (d - g_playerDist) * 0.3f : d;
                    g_playerDistT = nowMs();
                }
                if (v[1] > 40) {
                    g_trackU = ((float)v[2] / v[1] * 4.f + 2.f) / g_w; g_trackV = ((float)v[3] / v[1] * 4.f + 2.f) / g_h;
                    g_trackT = nowMs();
                }
            }
            g_ctx->CopyResource(g_seedStage[g_seedFrame % 3], g_seedZ);
            g_seedFrame++;
        }
    }
    g_ctx->CSSetShader(g_csMask, nullptr, 0);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &g_maskUAV, nullptr);
    g_ctx->Dispatch((g_w + 7) / 8, (g_h + 7) / 8, 1);
    ID3D11ShaderResourceView* ns[4] = {}; ID3D11UnorderedAccessView* nu = nullptr;
    g_ctx->CSSetShaderResources(0, 4, ns); g_ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
    g_maskUsed = true; g_maskFromStencil = st;
}
static float g_lastTV[16], g_lastRV[16];
static bool g_frameHasUI;   // last warp's target / rendered world->view (re-based), for frame dumps
static bool doFrameWarp(bool extra = false) {
    if (!extra) g_warpedThisFrame = false;
    if (!S.warp || !g_ngxReady || !g_captured || !g_haveCam || !S.calibrated || !g_hudless) return false;
    float tV[16], rV[16];
    if (!buildTarget(tV, rV, g_lastWarpYawDeg, g_lastWarpPitchDeg, extra)) return false;
    memcpy(g_lastTV, tV, 64); memcpy(g_lastRV, rV, 64);
    if (!extra) {
        buildCharacterMask();   // extra presents reuse the frame's mask
        // keep the frame's image with its UI: after Present the backbuffer's contents are undefined, and extra
        // presents still need the UI composited over the re-warped scene
        g_frameHasUI = g_uiDraws > 0;   // decided once per game frame (extra presents reuse it)
        if (g_uiSrc) g_ctx->CopyResource(g_uiSrc, g_bb);
    }
    if (!ngxEvaluate(tV, g_camP, rV, g_camP)) return false;
    ID3D11Texture2D* result = g_warped; ID3D11ShaderResourceView* resultSRV = g_warpedSRV;
    g_inpaintedThisFrame = false;
    if (S.inpaint && g_csInpaint && g_fixedUAV && g_inpCB && g_depthFSRV) {
        // rendered clip -> target clip, row-vector convention (same matrices the runtime was given)
        XMMATRIX P = XMLoadFloat4x4((XMFLOAT4X4*)g_camP);
        XMMATRIX VPr = XMLoadFloat4x4((XMFLOAT4X4*)rV) * P, VPt = XMLoadFloat4x4((XMFLOAT4X4*)tV) * P;
        XMMATRIX invM = XMMatrixInverse(nullptr, VPr) * VPt;
        struct { XMFLOAT4X4 m; float w, h, a, b; XMFLOAT4X4 invVPt, vpHist; float histOn, histDecay, c0, c1; XMFLOAT4X4 vpPrev; float prevOn, p0, p1, p2; } cb;
        XMStoreFloat4x4(&cb.m, invM); cb.w = (float)g_w; cb.h = (float)g_h;
        // History (prior-frame in-painting): the previous finished scene image and its camera. World is re-based on
        // each frame's own camera, so the history camera is shifted by the difference of the two positions.
        XMFLOAT3 curPos(g_camVi[12], g_camVi[13], g_camVi[14]);
        XMStoreFloat4x4(&cb.invVPt, XMMatrixInverse(nullptr, VPt));
        bool histOk = S.historyFill && g_histValid && g_history && nowMs() - g_histT < 100;
        XMMATRIX vpH = XMMatrixTranslation(curPos.x - g_histPos.x, curPos.y - g_histPos.y, curPos.z - g_histPos.z) * XMLoadFloat4x4(&g_histVP);
        XMStoreFloat4x4(&cb.vpHist, vpH);
        cb.histOn = histOk ? 1.f : 0.f; cb.histDecay = 0.97f; cb.c0 = cb.c1 = 0;
        if (!extra && g_prevPending >= 0) { g_prevActive = g_prevPending; g_prevPending = -1; }   // N-1 becomes active
        PrevSet& pv = g_prev[g_prevActive];
        bool prevOk = S.historyFill && pv.valid && pv.hudS && nowMs() - pv.t < 150;
        XMMATRIX vpP = XMMatrixTranslation(curPos.x - pv.pos.x, curPos.y - pv.pos.y, curPos.z - pv.pos.z) * XMLoadFloat4x4(&pv.vp);
        XMStoreFloat4x4(&cb.vpPrev, vpP); cb.prevOn = prevOk ? 1.f : 0.f; cb.p0 = cb.p1 = cb.p2 = 0;
        // edge band = 3x the largest shift (rotation part), at least 16 px
        float shiftX = fabsf(tanf(XMConvertToRadians(g_lastWarpYawDeg))) * g_camP[0] * g_w * 0.5f;
        float shiftY = fabsf(tanf(XMConvertToRadians(g_lastWarpPitchDeg))) * g_camP[5] * g_h * 0.5f;
        cb.a = S.edgeBand ? std::max(16.f, 3.f * shiftX + 8.f) : 0.f; cb.b = S.edgeBand ? std::max(16.f, 3.f * shiftY + 8.f) : 0.f;
        g_histUsedThisFrame = histOk;
        D3D11_MAPPED_SUBRESOURCE mp;
        if (SUCCEEDED(g_ctx->Map(g_inpCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cb, sizeof cb); g_ctx->Unmap(g_inpCB, 0);
            ID3D11ShaderResourceView* srvs[9] = {g_warpedSRV, g_hudlessSRV, g_depthFSRV, g_maskUsed ? g_maskSRV : nullptr, histOk ? g_historySRV : nullptr, g_stencilTexSRV,
                                                 prevOk ? pv.hudS : nullptr, prevOk ? pv.depS : nullptr, prevOk ? pv.stenS : nullptr};
            g_ctx->CSSetShader(g_csInpaint, nullptr, 0);
            g_ctx->CSSetSamplers(0, 1, &g_linSampler);
            g_ctx->CSSetConstantBuffers(0, 1, &g_inpCB);
            g_ctx->CSSetShaderResources(0, 9, srvs);
            g_ctx->CSSetUnorderedAccessViews(0, 1, &g_fixedUAV, nullptr);
            g_ctx->Dispatch((g_w + 7) / 8, (g_h + 7) / 8, 1);
            ID3D11ShaderResourceView* ns[9] = {}; ID3D11UnorderedAccessView* nu = nullptr;
            g_ctx->CSSetShaderResources(0, 9, ns); g_ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
            result = g_fixed; resultSRV = g_fixedSRV; g_inpaintedThisFrame = true;
            // this frame becomes the history for the next one
            if (g_history) {
                g_ctx->CopyResource(g_history, g_fixed);
                XMStoreFloat4x4(&g_histVP, VPt); g_histPos = curPos; g_histValid = true; g_histT = nowMs();
            }
            // this game frame (as rendered, with depth and stencil) becomes the previous rendered frame next time
            if (!extra) {
                PrevSet& nx = g_prev[1 - g_prevActive];
                if (nx.hud && nx.dep && nx.sten) {
                    g_ctx->CopyResource(nx.hud, g_hudless); g_ctx->CopyResource(nx.dep, g_depthF); g_ctx->CopyResource(nx.sten, g_stencilTex);
                    XMStoreFloat4x4(&nx.vp, VPr); nx.pos = curPos; nx.valid = true; nx.t = nowMs();
                    g_prevPending = 1 - g_prevActive;
                }
            }
        }
    }
    if (g_frameHasUI && g_uiSrcSRV && g_csComposite) {
        ID3D11ShaderResourceView* srvs[3] = {g_uiSrcSRV, g_hudlessSRV, resultSRV};
        g_ctx->CSSetShader(g_csComposite, nullptr, 0);
        g_ctx->CSSetShaderResources(0, 3, srvs);
        g_ctx->CSSetUnorderedAccessViews(0, 1, &g_finalUAV, nullptr);
        g_ctx->Dispatch((g_w + 7) / 8, (g_h + 7) / 8, 1);
        ID3D11ShaderResourceView* ns[3] = {}; ID3D11UnorderedAccessView* nu = nullptr;
        g_ctx->CSSetShaderResources(0, 3, ns); g_ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
        g_ctx->CopyResource(g_bb, g_final);
    } else {
        g_ctx->CopyResource(g_bb, result);
    }
    g_warpedThisFrame = true;
    return true;
}

// Saves a texture as a 24-bit BMP (diagnostics only; stalls the GPU for a moment).
static void dumpTexture(ID3D11Texture2D* t, const wchar_t* name) {
    if (!t) return;
    D3D11_TEXTURE2D_DESC d; t->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr; if (FAILED(g_dev->CreateTexture2D(&sd, nullptr, &st))) return;
    g_ctx->CopyResource(st, t);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        UINT W = d.Width, H = d.Height, row = (W * 3 + 3) & ~3u;
        std::vector<uint8_t> px(row * H);
        bool r8 = d.Format == DXGI_FORMAT_R8_UNORM;
        for (UINT y = 0; y < H; y++) {
            const uint8_t* src = (const uint8_t*)m.pData + y * m.RowPitch; uint8_t* dst = px.data() + (H - 1 - y) * row;
            for (UINT x = 0; x < W; x++) {
                if (r8) { dst[x * 3] = dst[x * 3 + 1] = dst[x * 3 + 2] = src[x]; }
                else { dst[x * 3] = src[x * 4 + 2]; dst[x * 3 + 1] = src[x * 4 + 1]; dst[x * 3 + 2] = src[x * 4]; }
            }
        }
        g_ctx->Unmap(st, 0);
        BITMAPFILEHEADER fh{}; BITMAPINFOHEADER ih{};
        fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + (DWORD)px.size();
        ih.biSize = sizeof ih; ih.biWidth = W; ih.biHeight = H; ih.biPlanes = 1; ih.biBitCount = 24; ih.biSizeImage = (DWORD)px.size();
        FILE* f = _wfopen((g_dir + name).c_str(), L"wb");
        if (f) { fwrite(&fh, sizeof fh, 1, f); fwrite(&ih, sizeof ih, 1, f); fwrite(px.data(), 1, px.size(), f); fclose(f); }
    }
    st->Release();
}
static void tuneLead() {
    if (!S.lookAheadAuto || !lookAheadActive() || !g_warpedThisFrame) return;
    double t = nowMs(), vx, vy;
    { std::lock_guard<std::mutex> lk(g_mouseMx); velocity(t, 20.0, vx, vy); }
    double w = XMConvertToRadians(g_lastWarpYawDeg), v = S.yawPerCount * vx;    // rad, rad per ms
    if (fabs(v) * 1000 > XMConvertToRadians(30.f) && fabsf(g_lastWarpYawDeg) < S.maxWarpDeg * 0.6f) { g_leadNum += w * v; g_leadDen += v * v; }
    if (g_leadT0 <= 0) g_leadT0 = t;
    if (t - g_leadT0 > 500) {
        if (g_leadDen > 0) {
            float residual = float(g_leadNum / g_leadDen);   // ms of hand motion the render is still behind (+) or ahead (-)
            g_leadResidualMs = residual;
            // drive the render to sit leadBiasMs AHEAD of the hand: warps then mostly pull back, uncovering
            // what was on screen moments ago, which the history fill can restore exactly
            // bounded and slow: the game also turns the camera by itself (auto-follow while running), which no
            // amount of mouse prediction can remove, so an unbounded integrator would wind up
            g_extraLeadMs = std::clamp(g_extraLeadMs + 0.25f * (residual + S.leadBiasMs), 0.f, 15.f);
            static double lastSave; if (t - lastSave > 10000) { lastSave = t; iniW(L"LookAheadExtraMs", g_extraLeadMs); }
        }
        g_leadNum = g_leadDen = 0; g_leadT0 = t;
    }
}
// ============================================================ draw-ahead
// Once a frame the game hands its camera to the renderer (a render-only copy; see discovery.inl, section 8). The
// copy is turned, around the orbit pivot, to where the hand is expected to be when the frame is presented: the
// counts the game has not been given yet, the part of its newest batch its camera has not turned yet, and the
// hand's speed carried over the measured time from hand-over to present. The game's own camera and aim are never
// touched (unlike the input-level look-ahead, which has to feed the game predicted counts and pay them back).
// Each turn is remembered with the view matrix it produced; at present the frame's turn is found by that view.
struct DaEntry { double t; XMFLOAT4X4 T, Ti; float dy, dp, v[6]; bool used; };
static DaEntry g_da[8]; static int g_daHead; static std::mutex g_daMx;
// The turn the previous hand-over applied. The camera keeps last frame's world and view (0x14, 0x394; copied from
// 0x54 and 0x2D4 by the game, unturned) for TAA, motion vectors and temporal shadows. They must carry the turn that
// frame was actually drawn with, or every change of turn (start, stop, reversal) misaligns history: ghosting.
static XMFLOAT4X4 g_daPrevT = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
static void drawAheadAtHandover(uint8_t* cam) {
    double t = nowMs();
    XMFLOAT4X4 w; memcpy(&w, cam + 0x14, 64);
    float gyaw, gpitch; yawPitchOf(&w._11, gyaw, gpitch);
    float dy = 0, dp = 0;
    if (drawAheadWanted() && fabsf(gpitch) < 1.2f) {
        sampleMouseEarly();
        std::lock_guard<std::mutex> lk(g_mouseMx);
        if (t - g_lastGamePoll < 120) {   // the game is reading the mouse (not a menu, map or cutscene)
            double vx, vy; handSlope(t, 12.0, vx, vy);
            double L = std::clamp(g_daLeadMs, 0.0, 60.0) * S.drawAheadVelocity;
            double px = (double)g_actualX + vx * L - (double)g_consumedX, py = (double)g_actualY + vy * L - (double)g_consumedY;
            float remY, remP;   // the newest batch's share the game camera has not turned yet
            if (g_batchSeq != g_batchSeen) { remY = S.yawPerCount * g_batchX; remP = S.pitchPerCount * g_batchY; }
            else { remY = batchRemainder(g_bYaw, wrapPi(gyaw - g_b0Yaw)); remP = batchRemainder(g_bPitch, gpitch - g_b0Pitch); }
            float lim = XMConvertToRadians(S.drawAheadMaxDeg);
            dy = std::clamp(S.yawPerCount * (float)px + remY, -lim, lim);
            dp = std::clamp(S.pitchPerCount * (float)py + remP, -lim, lim);
            dp = std::clamp(gpitch + dp, -1.25f, 1.25f) - gpitch;
            static int dbg; if (S.drawAheadDebug && (++dbg % 15) == 0) logf("draw-ahead debug: px %.1f (v %.3f/ms, L %.1f) remY %.5f -> dy %.3f deg dp %.3f deg", px, vx, L, remY, XMConvertToDegrees(dy), XMConvertToDegrees(dp));
        }
    }
    XMMATRIX T = XMMatrixIdentity();
    {   // last frame's camera (history) gets last frame's turn
        XMMATRIX Tp = XMLoadFloat4x4(&g_daPrevT);
        if (!XMMatrixIsIdentity(Tp)) {
            XMMATRIX Tpi = XMMatrixInverse(nullptr, Tp);
            { XMFLOAT4X4 m; memcpy(&m, cam + 0x14, 64); XMStoreFloat4x4(&m, XMLoadFloat4x4(&m) * Tp); memcpy(cam + 0x14, &m, 64); }
            { XMFLOAT4X4 m; memcpy(&m, cam + 0x394, 64); XMStoreFloat4x4(&m, Tpi * XMLoadFloat4x4(&m)); memcpy(cam + 0x394, &m, 64); }
        }
    }
    if (dy != 0 || dp != 0) {
        XMMATRIX Rr = XMLoadFloat4x4(&w); Rr.r[3] = XMVectorSet(0, 0, 0, 1);
        XMVECTOR pos = XMVectorSet(w._41, w._42, w._43, 1);
        XMVECTOR piv = XMVectorSetW(pos + XMVector3TransformNormal(orbitPivotQ(), Rr), 1);
        XMVECTOR right = XMVector3Normalize(XMVectorSet(w._11, w._12, w._13, 0));
        T = XMMatrixTranslationFromVector(XMVectorNegate(XMVectorSetW(piv, 0))) * XMMatrixRotationAxis(right, dp) * XMMatrixRotationY(dy) *
            XMMatrixTranslationFromVector(XMVectorSetW(piv, 0));
        XMMATRIX Ti = XMMatrixInverse(nullptr, T);
        for (int o : {0x54, 0x94, 0xD4}) { XMFLOAT4X4 m; memcpy(&m, cam + o, 64); XMStoreFloat4x4(&m, XMLoadFloat4x4(&m) * T); memcpy(cam + o, &m, 64); }
        for (int o : {0x214, 0x2D4}) { XMFLOAT4X4 m; memcpy(&m, cam + o, 64); XMStoreFloat4x4(&m, Ti * XMLoadFloat4x4(&m)); memcpy(cam + o, &m, 64); }
        g_daTurned++;
    }
    XMStoreFloat4x4(&g_daPrevT, T);
    std::lock_guard<std::mutex> lk(g_daMx);
    DaEntry& e = g_da[g_daHead]; g_daHead = (g_daHead + 1) % 8;
    e.t = t; e.dy = dy; e.dp = dp; e.used = false;
    XMStoreFloat4x4(&e.T, T); XMStoreFloat4x4(&e.Ti, XMMatrixInverse(nullptr, T));
    const float* v = (const float*)(cam + 0x2D4); e.v[0] = v[0]; e.v[1] = v[1]; e.v[2] = v[2]; e.v[3] = v[8]; e.v[4] = v[9]; e.v[5] = v[10];
}
// At present: which turn the presented frame was drawn with; the game's own camera of that frame.
static void resolveDrawAhead() {
    memcpy(g_camViG, g_camVi, 64); memcpy(g_camVG, g_camV, 64); g_daFrameYaw = g_daFramePitch = 0;
    if (!g_daHooked) return;
    std::lock_guard<std::mutex> lk(g_daMx);
    const float m[6] = {g_camV[0], g_camV[1], g_camV[2], g_camV[8], g_camV[9], g_camV[10]};
    auto matches = [&](const DaEntry& e) { if (e.t <= 0) return false; for (int i = 0; i < 6; i++) if (fabsf(m[i] - e.v[i]) >= 2e-4f) return false; return true; };
    int nMatch = 0; for (int k = 0; k < 8; k++) nMatch += matches(g_da[k]);
    for (int k = 0; k < 8; k++) {
        DaEntry& e = g_da[(g_daHead + 7 - k) % 8];
        if (!matches(e)) continue;
        // (time from hand-over to present: only measurable while the camera moves, when one entry alone matches)
        if (!e.used && nMatch == 1) { e.used = true; double age = nowMs() - e.t; if (age >= 0 && age < 100) g_daLeadMs += (age - g_daLeadMs) * 0.1; }
        if (e.dy != 0 || e.dp != 0) {
            XMStoreFloat4x4((XMFLOAT4X4*)g_camViG, XMLoadFloat4x4((XMFLOAT4X4*)g_camVi) * XMLoadFloat4x4(&e.Ti));
            XMStoreFloat4x4((XMFLOAT4X4*)g_camVG, XMLoadFloat4x4(&e.T) * XMLoadFloat4x4((XMFLOAT4X4*)g_camV));
            g_daFrameYaw = e.dy; g_daFramePitch = e.dp;
        }
        { static int dbg; if (S.drawAheadDebug && (++dbg % 15) == 0) logf("draw-ahead debug: present matched entry %d of %d (age %.1f ms) dy %.3f deg", k, nMatch, nowMs() - e.t, XMConvertToDegrees(e.dy)); }
        g_daMatched++;
        return;
    }
    g_daMissed++;
}
#include "discovery.inl"
static bool readR8(ID3D11Texture2D* t, std::vector<uint8_t>& out) {
    if (!t) return false;
    D3D11_TEXTURE2D_DESC d; t->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr; if (FAILED(g_dev->CreateTexture2D(&sd, nullptr, &st))) return false;
    g_ctx->CopyResource(st, t);
    D3D11_MAPPED_SUBRESOURCE m; bool ok = SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
    if (ok) { out.resize(size_t(d.Width) * d.Height); for (UINT y = 0; y < d.Height; y++) memcpy(&out[size_t(y) * d.Width], (uint8_t*)m.pData + y * m.RowPitch, d.Width); g_ctx->Unmap(st, 0); }
    st->Release(); return ok;
}
// Which stencil values cover the character (inside the depth/ellipse mask) compared with the rest of the screen?
static void logStencilStats(int k) {
    std::vector<uint8_t> st, mk;
    if (!readR8(g_stencilTex, st)) return;
    bool haveMask = g_maskUsed && readR8(g_mask, mk);
    size_t in[256] = {}, out[256] = {}, nin = 0, nout = 0;
    for (size_t i = 0; i < st.size(); i++) { if (haveMask && mk[i]) { in[st[i]]++; nin++; } else { out[st[i]]++; nout++; } }
    logf("stencil dump %d: %zu pixels in character mask, %zu outside", k, nin, nout);
    for (int v = 0; v < 256; v++) if (in[v] || out[v])
        logf("   stencil %3d (0x%02X): %5.1f%% of mask, %5.1f%% of rest", v, v, nin ? 100.0 * in[v] / nin : 0.0, nout ? 100.0 * out[v] / nout : 0.0);
}
static void dumpRawR32(ID3D11Texture2D* t, const wchar_t* name) {
    if (!t) return;
    D3D11_TEXTURE2D_DESC d; t->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Texture2D* stg = nullptr; if (FAILED(g_dev->CreateTexture2D(&sd, nullptr, &stg))) return;
    g_ctx->CopyResource(stg, t);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
        FILE* f = _wfopen((g_dir + name).c_str(), L"wb");
        if (f) { for (UINT y = 0; y < d.Height; y++) fwrite((uint8_t*)m.pData + y * m.RowPitch, 4, d.Width, f); fclose(f); }
        g_ctx->Unmap(stg, 0);
    }
    stg->Release();
}
static double g_teleStart; static int g_dumps;
static bool g_autoForceTele;
static void maybeDumpFrames() {
    if (!g_tele || g_dumps >= 3 || !g_warpedThisFrame) return;
    double el = nowMs() - g_teleStart;
    double when[3] = {2000, 6500, 11000};
    if (g_autoStart) {   // fixed moments of the script: mid-turn, just after the hard stop, just after the reversal
        static const double at[3] = {1700, 2060, 3460};
        if (nowMs() - g_autoStart < at[g_dumps]) return;
    }
    // prefer a moment with a visible warp, but never skip a dump entirely
    else if (el < when[g_dumps] || (fabsf(g_lastWarpYawDeg) < 1.0f && el < when[g_dumps] + 1500)) return;
    wchar_t n[64]; int k = g_dumps + 1;
    swprintf(n, 64, L"JC3Reflex2_dump%d_1_original.bmp", k); dumpTexture(g_hudless, n);
    swprintf(n, 64, L"JC3Reflex2_dump%d_2_nvidia_warp.bmp", k); dumpTexture(g_warped, n);
    swprintf(n, 64, L"JC3Reflex2_dump%d_3_final.bmp", k); dumpTexture(g_inpaintedThisFrame ? g_fixed : g_warped, n);
    swprintf(n, 64, L"JC3Reflex2_dump%d_4_mask.bmp", k); if (g_maskUsed) dumpTexture(g_mask, n);
    swprintf(n, 64, L"JC3Reflex2_dump%d_5_stencil.bmp", k); dumpTexture(g_stencilTex, n);
    if (g_prev[g_prevActive].valid) {
        swprintf(n, 64, L"JC3Reflex2_dump%d_8_prev_original.bmp", k); dumpTexture(g_prev[g_prevActive].hud, n);
        swprintf(n, 64, L"JC3Reflex2_dump%d_9_prev_stencil.bmp", k); dumpTexture(g_prev[g_prevActive].sten, n);
        swprintf(n, 64, L"JC3Reflex2_dump%d_prev_depth.r32", k); dumpRawR32(g_prev[g_prevActive].dep, n);
    }
    logStencilStats(k);
    {   // raw depth (float32) + cameras, so real frames can be replayed offline through the runtime and the shaders
        D3D11_TEXTURE2D_DESC d; g_depthF->GetDesc(&d);
        D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
        ID3D11Texture2D* stg = nullptr;
        if (SUCCEEDED(g_dev->CreateTexture2D(&sd, nullptr, &stg))) {
            g_ctx->CopyResource(stg, g_depthF);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(g_ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
                swprintf(n, 64, L"JC3Reflex2_dump%d_6_depth.r32", k);
                FILE* f = _wfopen((g_dir + n).c_str(), L"wb");
                if (f) { for (UINT y = 0; y < d.Height; y++) fwrite((uint8_t*)m.pData + y * m.RowPitch, 4, d.Width, f); fclose(f); }
                g_ctx->Unmap(stg, 0);
            }
            stg->Release();
        }
        swprintf(n, 64, L"JC3Reflex2_dump%d_7_cameras.txt", k);
        FILE* f = _wfopen((g_dir + n).c_str(), L"w");
        if (f) {
            auto mat = [&](const char* nm, const float* m) { fprintf(f, "%s", nm); for (int i = 0; i < 16; i++) fprintf(f, " %.9g", m[i]); fprintf(f, "\n"); };
            fprintf(f, "size %u %u\n", g_w, g_h);
            mat("P", g_camP); mat("V", g_camV); mat("Vi", g_camVi); mat("targetW2V_rebased", g_lastTV); mat("renderedW2V_rebased", g_lastRV);
            fprintf(f, "pivotQ %.6f %.6f %.6f\nplayerDist %.4f\nwarpDeg %.4f %.4f\n", g_pivotQ.x, g_pivotQ.y, g_pivotQ.z, g_playerDist, g_lastWarpYawDeg, g_lastWarpPitchDeg);
            {   // previous rendered frame (prior-frame fill source) and its camera, re-based on its own position
                PrevSet& pv = g_prev[g_prevActive];
                if (pv.valid) {
                    fprintf(f, "prevPos %.6f %.6f %.6f\ncurPos %.6f %.6f %.6f\nprevAgeMs %.2f\n", pv.pos.x, pv.pos.y, pv.pos.z, g_camVi[12], g_camVi[13], g_camVi[14], nowMs() - pv.t);
                    mat("prevVP", &pv.vp._11);
                }
            }
            fclose(f);
        }
    }
    logf("frame dump %d: warp yaw %.2f pitch %.2f deg, pivot (%.2f %.2f %.2f)", k, g_lastWarpYawDeg, g_lastWarpPitchDeg, g_pivotQ.x, g_pivotQ.y, g_pivotQ.z);
    g_dumps++;
}
static void telemetry() {
    double t = nowMs();
    static double lastAutoCheck;
    if (!g_tele && !g_autoStart && t - lastAutoCheck > 500) {
        lastAutoCheck = t;
        std::wstring f = g_dir + L"JC3Reflex2_autotest.txt";
        if (FILE* af = _wfopen(f.c_str(), L"r")) {
            int cap = -1; if (fscanf(af, "%d", &cap) != 1) cap = -1; fclose(af); DeleteFileW(f.c_str());
            if (cap >= 0) { S.fpsCap = cap; applyReflex(); }
            autoBuild(); g_autoUsedX = g_autoUsedY = 0; g_autoStart = t;
            logf("autotest started (FPS cap %d)", S.fpsCap);
        }
    }
    if (g_autoStart && !g_tele && t - g_autoStart < 100) g_autoForceTele = true;
    bool telKey = keyPressed(S.keyTelemetry);
    if (telKey && !g_tele && !g_autoStart && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {   // Shift+F10: the scripted autotest
        telKey = false;
        autoBuild(); g_autoUsedX = g_autoUsedY = 0; g_autoStart = t; g_autoForceTele = true;
        logf("autotest started from the keyboard (FPS cap %d)", S.fpsCap);
    }
    if ((telKey || g_autoForceTele) && !g_tele) {
        g_autoForceTele = false;
        std::wstring p = g_dir + L"JC3Reflex2_telemetry.csv";
        g_tele = _wfopen(p.c_str(), L"w");
        if (g_tele) { fprintf(g_tele, "t_ms,frame,haveCam,captured,uiDraws,yaw,pitch,camx,camy,camz,pendX,pendY,consX,consY,lastPollAge,warped,warpYaw,warpPitch,kYaw,kPitch,qx,qy,qz,remYaw,remPitch,fpsCap,predX,actualX,daYaw,daPitch,daLeadMs,actualY\n"); g_teleEnd = t + 15000; g_teleStart = t; g_dumps = 0; logf("telemetry started");
            if (g_autoStart) g_teleEnd = g_autoStart + kAutoLenMs;
            else if (displayWarpWanted() && g_seqLeft <= 0) g_seqLeft = 90; }
    }
    if (g_autoStart && g_seqLeft <= 0 && displayWarpWanted()) { static double seqFor; if (seqFor != g_autoStart && t - g_autoStart > 1850) { seqFor = g_autoStart; g_seqLeft = 90; } }
    if (g_autoStart && t - g_autoStart > kAutoLenMs + 200) { g_autoStart = 0; logf("autotest done"); }
    if (!g_tele) return;
    float yaw = 0, pitch = 0; if (g_haveCam) yawPitchOf(g_camViG, yaw, pitch);
    long px, py; long long cx, cy; double lp;
    { std::lock_guard<std::mutex> lk(g_mouseMx); px = g_pendX; py = g_pendY; cx = g_consumedX; cy = g_consumedY; lp = g_lastGamePoll; }
    fprintf(g_tele, "%.3f,%llu,%d,%d,%d,%.6f,%.6f,%.3f,%.3f,%.3f,%ld,%ld,%lld,%lld,%.2f,%d,%.4f,%.4f,%.6g,%.6g,%.3f,%.3f,%.3f,%.5f,%.5f,%d,%.1f,%lld,%.4f,%.4f,%.2f,%lld\n", t, g_frame, g_haveCam,
            g_captured, g_uiDraws, yaw, pitch, g_camVi[12], g_camVi[13], g_camVi[14], px, py, cx, cy, t - lp, g_warpedThisFrame, g_lastWarpYawDeg,
            g_lastWarpPitchDeg, S.yawPerCount, S.pitchPerCount, g_pivotQ.x, g_pivotQ.y, g_pivotQ.z, g_remYaw, g_remPitch, S.fpsCap, g_lastPredX, (long long)(g_actualX), XMConvertToDegrees(g_daFrameYaw), XMConvertToDegrees(g_daFramePitch), g_daLeadMs, (long long)(g_actualY));
    if (t > g_teleEnd) { fclose(g_tele); g_tele = nullptr; logf("telemetry written"); }
}

using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
static PFN_Present oPresent;
// ---- sequence capture (diagnostics): the next presents, real and display-rate extras, as small images
struct SeqFrame { ID3D11Texture2D* st; char kind; double t; float warpYaw, warpPitch; double hand; };
static std::vector<SeqFrame> g_seq;
static void seqCapture(char kind) {
    if (g_seqLeft <= 0 || !g_csDown || !g_bbSRV) return;
    UINT sw = g_w / 4, sh = g_h / 4;
    if (!g_seqSmall) {
        D3D11_TEXTURE2D_DESC d{sw, sh, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        g_dev->CreateTexture2D(&d, nullptr, &g_seqSmall); if (g_seqSmall) g_dev->CreateUnorderedAccessView(g_seqSmall, nullptr, &g_seqSmallUAV);
    }
    if (!g_seqSmallUAV) return;
    // copy first: the backbuffer is still bound as a render target (overlay), and D3D11 will not let a bound
    // render target be read as a texture at the same time
    if (!g_seqFull) {
        D3D11_TEXTURE2D_DESC fd; ((ID3D11Texture2D*)g_bb)->GetDesc(&fd);
        fd.BindFlags = D3D11_BIND_SHADER_RESOURCE; fd.MiscFlags = 0; fd.CPUAccessFlags = 0; fd.Usage = D3D11_USAGE_DEFAULT;
        if (SUCCEEDED(g_dev->CreateTexture2D(&fd, nullptr, &g_seqFull))) g_dev->CreateShaderResourceView(g_seqFull, nullptr, &g_seqFullSRV);
    }
    if (!g_seqFullSRV) return;
    g_ctx->CopyResource(g_seqFull, g_bb);
    g_ctx->CSSetShader(g_csDown, nullptr, 0);
    g_ctx->CSSetShaderResources(0, 1, &g_seqFullSRV);
    g_ctx->CSSetUnorderedAccessViews(0, 1, &g_seqSmallUAV, nullptr);
    g_ctx->Dispatch((sw + 7) / 8, (sh + 7) / 8, 1);
    ID3D11ShaderResourceView* ns = nullptr; ID3D11UnorderedAccessView* nu = nullptr;
    g_ctx->CSSetShaderResources(0, 1, &ns); g_ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
    D3D11_TEXTURE2D_DESC d{sw, sh, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
    SeqFrame f{}; if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &f.st))) return;
    g_ctx->CopyResource(f.st, g_seqSmall);
    double hx, hy; { std::lock_guard<std::mutex> lk(g_mouseMx); handAt(nowMs(), S.smoothMs, hx, hy); }
    f.kind = kind; f.t = nowMs(); f.warpYaw = g_lastWarpYawDeg; f.warpPitch = g_lastWarpPitchDeg; f.hand = hx;
    g_seq.push_back(f);
    if (--g_seqLeft == 0) {   // write everything out
        std::wstring dir = g_dir + L"JC3Reflex2_seq"; CreateDirectoryW(dir.c_str(), nullptr);
        FILE* idx = _wfopen((dir + L"\\index.csv").c_str(), L"w");
        if (idx) fprintf(idx, "n,kind,t_ms,warpYaw,warpPitch,handX\n");
        for (size_t i = 0; i < g_seq.size(); i++) {
            auto& q = g_seq[i];
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(g_ctx->Map(q.st, 0, D3D11_MAP_READ, 0, &m))) {
                UINT row = (sw * 3 + 3) & ~3u; std::vector<uint8_t> px(row * sh);
                for (UINT y = 0; y < sh; y++) for (UINT x = 0; x < sw; x++) {
                    const uint8_t* sp = (uint8_t*)m.pData + y * m.RowPitch + x * 4; uint8_t* dp = &px[(sh - 1 - y) * row + x * 3];
                    dp[0] = sp[2]; dp[1] = sp[1]; dp[2] = sp[0];
                }
                g_ctx->Unmap(q.st, 0);
                BITMAPFILEHEADER fh{}; BITMAPINFOHEADER ih{};
                fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + (DWORD)px.size();
                ih.biSize = sizeof ih; ih.biWidth = sw; ih.biHeight = sh; ih.biPlanes = 1; ih.biBitCount = 24; ih.biSizeImage = (DWORD)px.size();
                wchar_t n[64]; swprintf(n, 64, L"\\%03zu_%c.bmp", i, q.kind);
                FILE* f2 = _wfopen((dir + n).c_str(), L"wb");
                if (f2) { fwrite(&fh, sizeof fh, 1, f2); fwrite(&ih, sizeof ih, 1, f2); fwrite(px.data(), 1, px.size(), f2); fclose(f2); }
            }
            if (idx) fprintf(idx, "%zu,%c,%.3f,%.4f,%.4f,%.1f\n", i, q.kind, q.t, q.warpYaw, q.warpPitch, q.hand);
            q.st->Release();
        }
        if (idx) fclose(idx);
        g_seq.clear();
        logf("sequence capture written (%s)", "JC3Reflex2_seq");
    }
}
static void waitUntil(double t) {
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    double now;
    while ((now = nowMs()) < t) {
        double left = t - now;
        if (left > 1.5 && timer) {
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((left - 1.0) * 10000.0);
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE); WaitForSingleObject(timer, 100);
        } else YieldProcessor();
    }
}
// Runs right after the game's Present, inside the time the frame cap would otherwise spend sleeping.
static void displayRateLoop(IDXGISwapChain* sc) {
    static double frameStart;
    if (!displayWarpWanted()) { frameStart = 0; return; }
    double interval = 1000.0 / S.fpsCap, now = nowMs();
    double deadline = frameStart > 0 ? frameStart + interval : now;
    if (deadline < now - interval) deadline = now;            // fell behind (long frame): don't try to catch up
    if (g_warpedThisFrame && g_ctx1 && g_myState) {
        double step = 1000.0 / displayHz();
        for (double next = now + step; next + step * 0.25 < deadline; next += step) {
            waitUntil(next);
            sampleMouseEarly();
            ID3DDeviceContextState* prev = nullptr;
            g_ctx1->SwapDeviceContextState(g_myState, &prev);
            g_ourCalls = true;
            bool ok = doFrameWarp(true);
            if (ok) { tuneLead(); drawOverlay(); seqCapture('e'); }
            g_ourCalls = false;
            g_ctx1->SwapDeviceContextState(prev, nullptr);
            rel(prev);
            if (!ok) break;   // never present a backbuffer that was not rewritten
            oPresent(sc, 0, 0);
            g_extraPresents++;
        }
    }
    waitUntil(deadline);
    frameStart = deadline;
    static double lastLog;
    if (nowMs() - lastLog > 5000) { logf("display-rate warp: %d Hz display, %d fps cap, extra presents in the last second %d; draw-ahead %s: turned %d, frames matched %d, unmatched %d, hand-over to present %.1f ms", displayHz(), S.fpsCap, g_extraPerSec, drawAheadWanted() ? "active" : "standby", g_daTurned.load(), g_daMatched.load(), g_daMissed.load(), g_daLeadMs); lastLog = nowMs(); }
}
void jc3PresentBefore(IDXGISwapChain* sc, UINT flags) {
    if (sc != g_sc && !g_sc) g_sc = sc;
    if (sc == g_sc && !(flags & DXGI_PRESENT_TEST)) {
        if (!g_bb) sc->GetBuffer(0, IID_PPV_ARGS(&g_bb));
        if (keyPressed(S.keyWarp)) { S.warp = !S.warp; saveToggles(); logf("Frame Warp %s", S.warp ? "on" : "off"); }
        if (keyPressed(S.keyOverlay)) { S.overlay = !S.overlay; saveToggles(); }
        if (keyPressed(S.keyDetails)) { S.details = !S.details; saveToggles(); }
        if (keyPressed(S.keyReflex)) { S.reflexMode = (S.reflexMode + 1) % 3; saveToggles(); }
        if (keyPressed(S.keyInpaint)) { S.inpaint = !S.inpaint; saveToggles(); logf("in-paint %s", S.inpaint ? "on" : "off"); }
        if (keyPressed(S.keyLookAhead)) {
            static float saved = 1.0f;
            if (S.lookAhead > 0) { saved = S.lookAhead; S.lookAhead = 0; } else S.lookAhead = saved > 0 ? saved : 1.0f;
            saveToggles(); logf("look-ahead %.2f", S.lookAhead);
        }
        if (keyPressed(S.keyStrength)) {
            S.strength = S.strength > 0.8f ? 0.75f : S.strength > 0.6f ? 0.5f : S.strength > 0.3f ? 0.25f : 1.0f;
            saveToggles(); logf("strength %.0f%%", S.strength * 100);
        }
        if (keyPressed(S.keyFpsCap)) {
            static const int caps[] = {0, 30, 60, 120, 240};
            int i = 0; while (i < 5 && caps[i] != S.fpsCap) i++;
            S.fpsCap = caps[(i + 1) % 5]; saveToggles(); logf("FPS cap %d", S.fpsCap);
        }
        applyReflex();
        surveyFrameBoundary();
        traceFrame();
        viewProbeFrame();
        drawAheadTestFrame();
        injectKeyFrame();
        { static double lc; double tn = nowMs(); if (tn - lc > 300) { lc = tn; std::wstring f = g_dir + L"JC3Reflex2_shot.txt";
            if (GetFileAttributesW(f.c_str()) != INVALID_FILE_ATTRIBUTES && g_uiSrc) { DeleteFileW(f.c_str()); dumpTexture(g_uiSrc, L"JC3Reflex2_shot.bmp"); } } }
        if (g_haveCam) { resolveDrawAhead(); calibrationAndPivotUpdate(); g_lastCamT = nowMs(); }
        g_presentCallT = nowMs();
        sampleMouseEarly();
        trackBatch();
        double lastPoll; { std::lock_guard<std::mutex> lk(g_mouseMx); lastPoll = g_lastGamePoll; }
        // camera age estimates: time from the newest input the camera reflects to the GPU finishing this frame
        float tail = g_latGpuTail > 0 ? g_latGpuTail : 0;
        float gameAge = float(g_presentCallT - lastPoll) + tail;
        if (gameAge < 200) g_camAgeGame = g_camAgeGame * 0.9f + gameAge * 0.1f;
        g_camAgeWarp = g_camAgeWarp * 0.9f + tail * 0.1f;

        ensureSized();
        if (g_ctx1 && g_myState) {
            ID3DDeviceContextState* prev = nullptr;
            g_ctx1->SwapDeviceContextState(g_myState, &prev);
            g_ourCalls = true;
            doFrameWarp();
            maybeDumpFrames();
            tuneLead();
            if (S.discovery) discoveryFrame();
            drawOverlay();
            seqCapture('r');
            g_ourCalls = false;
            g_ctx1->SwapDeviceContextState(prev, nullptr);
            rel(prev);
        }
        telemetry();
        marker(RENDERSUBMIT_END, g_nvFrame);
        marker(PRESENT_START, g_nvFrame);
    }
}
void jc3PresentAfter(IDXGISwapChain* sc, UINT flags) {
    if (sc == g_sc && !(flags & DXGI_PRESENT_TEST)) {
        marker(PRESENT_END, g_nvFrame);
        double t = nowMs();
        if (g_lastPresent > 0) {
            float ft = float(t - g_lastPresent);
            g_fpsAccumT += ft; g_fpsFrames++;
            if (g_fpsAccumT > 500) { g_fps = float(g_fpsFrames * 1000.0 / g_fpsAccumT); g_frameMs = float(g_fpsAccumT / g_fpsFrames); g_fpsAccumT = 0; g_fpsFrames = 0; }
        }
        g_lastPresent = t;
        if (t - g_lastLatQuery > 500) { g_lastLatQuery = t; queryLatency(); }
        // next frame begins: Reflex sleep, then simulation start
        g_nvFrame++;
        if (g_nvapi && S.reflexMode) NvAPI_D3D_Sleep(g_dev);
        displayRateLoop(sc);
        softwareLimiter();
        marker(SIMULATION_START, g_nvFrame);
        marker(SIMULATION_END, g_nvFrame);
        marker(RENDERSUBMIT_START, g_nvFrame);
        g_frame++;
        // if the camera buffer stops showing up (the game may rotate buffers), search all 256-byte buffers again
        static int missing; if (g_haveCam) missing = 0; else if (++missing > 60) { g_camCB = nullptr; missing = 0; }
        g_haveCam = false; g_captured = false; g_uiDraws = 0; g_prevRT0 = nullptr; g_drawsSinceBind = 0; g_bbBound = false; g_nMaps = 0;
    }
}
static HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    jc3PresentBefore(sc, flags);
    HRESULT hr = oPresent(sc, sync, flags);
    jc3PresentAfter(sc, flags);
    return hr;
}
using PFN_ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
static PFN_ResizeBuffers oResizeBuffers;
void jc3SwapchainReleasing(IDXGISwapChain* sc) {   // before a resize or the swap chain's end
    if (sc != g_sc) return;
    if (g_ctx) g_ctx->Flush();
    releaseSized(); rel(g_bb);
    if (g_imgui) ImGui_ImplDX11_InvalidateDeviceObjects();
}
static HRESULT STDMETHODCALLTYPE hkResizeBuffers(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    if (sc == g_sc) { jc3SwapchainReleasing(sc); logf("ResizeBuffers %ux%u", w, h); }
    return oResizeBuffers(sc, n, w, h, f, fl);
}
// ReShade: the game's swap chain (the real one under ReShade's). Extra frames are presented on it directly.
void jc3Swapchain(IDXGISwapChain* sc) {
    if (g_sc && g_sc != sc) return;
    g_sc = sc;
    if (!oPresent) oPresent = (PFN_Present)vfn(sc, 8);
    DXGI_SWAP_CHAIN_DESC d{}; sc->GetDesc(&d);
    logf("swap chain %ux%u fmt=%u (from ReShade)", d.BufferDesc.Width, d.BufferDesc.Height, d.BufferDesc.Format);
    if (d.OutputWindow && !g_origWndProc && S.blockKeysFromGame) {
        g_hwnd = d.OutputWindow;
        g_origWndProc = (WNDPROC)SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)hkWndProc);
    }
}

using PFN_CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
static PFN_CreateSwapChain oCreateSwapChain;
static HRESULT STDMETHODCALLTYPE hkCreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
    HRESULT hr = oCreateSwapChain(f, dev, d, out);
    if (SUCCEEDED(hr) && dev == g_dev && !g_sc) {
        g_sc = *out;
        logf("swap chain %ux%u fmt=%u", d->BufferDesc.Width, d->BufferDesc.Height, d->BufferDesc.Format);
        if (d->OutputWindow && !g_origWndProc && S.blockKeysFromGame) {
            g_hwnd = d->OutputWindow;
            g_origWndProc = (WNDPROC)SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)hkWndProc);
        }
        MH_CreateHook(vfn(*out, 8), (void*)hkPresent, (void**)&oPresent);
        MH_CreateHook(vfn(*out, 13), (void*)hkResizeBuffers, (void**)&oResizeBuffers);
        MH_EnableHook(MH_ALL_HOOKS);
    }
    return hr;
}

static void hookDInputEarly();
void jc3Device(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (g_dev) return;
    if (g_reshadeHost) hookDInputEarly();
    g_dev = dev; g_ctx = ctx;
    dev->QueryInterface(IID_PPV_ARGS(&g_dev1));
    ctx->QueryInterface(IID_PPV_ARGS(&g_ctx1));
    if (g_dev1) {
        D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
        if (FAILED(g_dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &g_myState))) logf("CreateDeviceContextState failed");
    }
    g_csDepth = compileCS("csDepth");
    g_csComposite = compileCS("csComposite");
    g_csMask = compileCS("csMask");
    g_csBlockInit = compileCS("csBlockInit");
    g_csBlockGrow = compileCS("csBlockGrow");
    g_csSeedNear = compileCS("csSeedNear");
    g_csBlockStats = compileCS("csBlockStats");
    g_csInpaint = compileCS("csInpaint");
    g_csStencil = compileCS("csStencil");
    g_csDown = compileCS("csDown");
    { D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX; dev->CreateSamplerState(&sd, &g_linSampler); }
    { D3D11_BUFFER_DESC bd{304, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0}; dev->CreateBuffer(&bd, nullptr, &g_inpCB); }
    { D3D11_BUFFER_DESC bd{64, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0}; dev->CreateBuffer(&bd, nullptr, &g_maskCB); }
    MH_CreateHook(vfn(ctx, 33), (void*)hkOMSetRT, (void**)&oOMSetRT);
    MH_CreateHook(vfn(ctx, 13), (void*)hkDraw, (void**)&oDraw);
    MH_CreateHook(vfn(ctx, 12), (void*)hkDrawIndexed, (void**)&oDrawIndexed);
    MH_CreateHook(vfn(ctx, 20), (void*)hkDrawIndexedInstanced, (void**)&oDrawIndexedInstanced);
    MH_CreateHook(vfn(ctx, 21), (void*)hkDrawInstanced, (void**)&oDrawInstanced);
    MH_CreateHook(vfn(ctx, 14), (void*)hkMap, (void**)&oMap);
    MH_CreateHook(vfn(ctx, 15), (void*)hkUnmap, (void**)&oUnmap);
    MH_CreateHook(vfn(ctx, 48), (void*)hkUpdateSubresource, (void**)&oUpdateSubresource);
    IDXGIDevice* dx; IDXGIAdapter* ad; IDXGIFactory* f;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dx)))) {
        dx->GetAdapter(&ad);
        DXGI_ADAPTER_DESC ds; ad->GetDesc(&ds); logf("adapter: %ls (vendor 0x%04X)", ds.Description, ds.VendorId);
        if (!g_reshadeHost) { ad->GetParent(IID_PPV_ARGS(&f)); MH_CreateHook(vfn(f, 10), (void*)hkCreateSwapChain, (void**)&oCreateSwapChain); f->Release(); }
        ad->Release(); dx->Release();
    }
    MH_EnableHook(MH_ALL_HOOKS);
    if (S.drawAhead) g_daHookedEarly = g_daHooked = installCamFinalizeHook();
    g_nvapi = NvAPI_Initialize() == NVAPI_OK;
    logf("NVAPI %s", g_nvapi ? "ok" : "unavailable");
    ngxInit();
}

using PFN_D3D11CreateDevice = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**,
                                               D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
static PFN_D3D11CreateDevice oD3D11CreateDevice;
static HRESULT WINAPI hkD3D11CreateDevice(IDXGIAdapter* a, D3D_DRIVER_TYPE t, HMODULE s, UINT fl, const D3D_FEATURE_LEVEL* fls, UINT n, UINT sdk,
                                          ID3D11Device** dev, D3D_FEATURE_LEVEL* lvl, ID3D11DeviceContext** ctx) {
    HRESULT hr = oD3D11CreateDevice(a, t, s, fl, fls, n, sdk, dev, lvl, ctx);
    if (hr == S_OK && dev && *dev && !g_dev) {
        ID3D11DeviceContext* c; (*dev)->GetImmediateContext(&c); c->Release();
        jc3Device(*dev, c);
    }
    return hr;
}

// The mouse's GetDeviceState lives in dinput8.dll's device class: hooked through a device of our own, so it is
// caught even when the game made its mouse before we were loaded.
static void hookDInputEarly() {
    HMODULE di = GetModuleHandleW(L"dinput8.dll"); if (!di) return;
    auto create = (PFN_DirectInput8Create)GetProcAddress(di, "DirectInput8Create"); if (!create) return;
    IDirectInput8A* in = nullptr;
    if (FAILED((oDirectInput8Create ? oDirectInput8Create : create)(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8A, (void**)&in, nullptr)) || !in) return;
    IDirectInputDevice8A* dev = nullptr;
    if (SUCCEEDED(in->CreateDevice(GUID_SysMouse, &dev, nullptr)) && dev) {
        g_probeDev = dev;
        if (!oGetDeviceState) MH_CreateHook(vfn(dev, 9), (void*)hkGetDeviceState, (void**)&oGetDeviceState);
        if (!oGetDeviceData) MH_CreateHook(vfn(dev, 10), (void*)hkGetDeviceData, (void**)&oGetDeviceData);
        MH_EnableHook(MH_ALL_HOOKS);
        logf("DirectInput device functions hooked");
        // (the probe device is kept: g_probeDev is compared against, and releasing it changes nothing hooked)
    }
    in->Release();
}
void jc3Init(HMODULE h, bool reshadeHost) {
    g_reshadeHost = reshadeHost;
    wchar_t path[MAX_PATH]; GetModuleFileNameW(h, path, MAX_PATH);
    g_dir = path; g_dir = g_dir.substr(0, g_dir.find_last_of(L"\\/") + 1);
    g_ini = g_dir + L"JC3Reflex2.ini";
    g_log = _wfopen((g_dir + L"JC3Reflex2.log").c_str(), L"w");
    loadSettings();
    if (S.discovery) discoveryInit();
    logf("JC3Reflex2 loaded%s (warp=%d reflex=%d calibrated=%d)", reshadeHost ? " as a ReShade add-on" : "", S.warp, S.reflexMode, S.calibrated);
    g_pollSecStart = nowMs();
    MH_Initialize();
    LoadLibraryW(L"d3d11.dll");
    LoadLibraryW(L"dinput8.dll");
    if (!reshadeHost) MH_CreateHookApi(L"d3d11", "D3D11CreateDevice", (void*)hkD3D11CreateDevice, (void**)&oD3D11CreateDevice);
    MH_CreateHookApi(L"dinput8", "DirectInput8Create", (void*)hkDirectInput8Create, (void**)&oDirectInput8Create);
    if (S.blockKeysFromGame) {  // experimental, off by default
        MH_CreateHookApi(L"user32", "GetKeyState", (void*)hkGetKeyState, (void**)&oGetKeyState);
        MH_CreateHookApi(L"user32", "PeekMessageA", (void*)hkPeekMessageA, (void**)&oPeekMessageA);
        MH_CreateHookApi(L"user32", "PeekMessageW", (void*)hkPeekMessageW, (void**)&oPeekMessageW);
        MH_CreateHookApi(L"user32", "GetMessageA", (void*)hkGetMessageA, (void**)&oGetMessageA);
        MH_CreateHookApi(L"user32", "GetMessageW", (void*)hkGetMessageW, (void**)&oGetMessageW);
    }
    MH_EnableHook(MH_ALL_HOOKS);
}
void jc3Shutdown() {
    if (S.calibrated) { iniW(L"YawPerCount", S.yawPerCount); iniW(L"PitchPerCount", S.pitchPerCount); iniW(L"Calibrated", 1, true); }
}
#ifndef JC3_RESHADE
BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(h); jc3Init(h, false); }
    else if (reason == DLL_PROCESS_DETACH) jc3Shutdown();
    return TRUE;
}
#endif
