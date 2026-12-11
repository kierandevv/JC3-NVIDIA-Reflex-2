// Discovery mode (included into jc3reflex2.cpp). Finds, while the user plays:
//   1. the call stack of the code that fills the camera constant buffer,
//   2. memory holding the game's field of view (values that track the projection as the FOV changes),
//   3. memory holding the game's camera position (values that track the camera position),
//   4. the instructions that write those addresses (hardware write watchpoints).
// Everything goes to JC3Reflex2_discovery.log. Nothing in the game is modified.
#include <thread>
#include <tlhelp32.h>
#include <psapi.h>

static FILE* g_dlog;
static std::mutex g_dlogMx;
static void dlogf(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_dlogMx);
    if (!g_dlog) return;
    SYSTEMTIME st; GetLocalTime(&st);
    fprintf(g_dlog, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list a; va_start(a, fmt); vfprintf(g_dlog, fmt, a); va_end(a);
    fputc('\n', g_dlog); fflush(g_dlog);
}
static uintptr_t g_exeBase, g_exeEnd;
static void describeAddr(uintptr_t a, char* out, size_t n) {
    if (a >= g_exeBase && a < g_exeEnd) { snprintf(out, n, "JustCause3.exe+0x%llX", (unsigned long long)(a - g_exeBase)); return; }
    HMODULE m = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)a, &m) && m) {
        wchar_t nm[MAX_PATH]; GetModuleFileNameW(m, nm, MAX_PATH);
        const wchar_t* b = wcsrchr(nm, L'\\'); snprintf(out, n, "%ls+0x%llX", b ? b + 1 : nm, (unsigned long long)(a - (uintptr_t)m));
        return;
    }
    snprintf(out, n, "heap 0x%llX", (unsigned long long)a);
}

// ---------------------------------------------------------------- 1. camera constant buffer call stack
static void discoveryCameraStack() {
    static int done;
    if (done >= 3) return;
    done++;
    void* fr[24]; USHORT n = RtlCaptureStackBackTrace(0, 24, fr, nullptr);
    dlogf("camera constant buffer filled from (stack %d):", done);
    for (USHORT i = 0; i < n; i++) { char b[160]; describeAddr((uintptr_t)fr[i], b, sizeof b); dlogf("   #%02u %s", i, b); }
}

// ---------------------------------------------------------------- memory scanning helpers
struct Region { uintptr_t base; size_t size; };
static std::vector<Region> writableRegions() {
    std::vector<Region> out;
    MEMORY_BASIC_INFORMATION mbi; uintptr_t a = 0x10000;
    while (a < 0x7FFFFFFF0000ull && VirtualQuery((void*)a, &mbi, sizeof mbi)) {
        uintptr_t b = (uintptr_t)mbi.BaseAddress; size_t s = mbi.RegionSize;
        bool rw = (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE)) && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
        if (mbi.State == MEM_COMMIT && rw && s < (1ull << 31)) out.push_back({b, s});
        a = b + s;
    }
    return out;
}
static bool safeReadF(uintptr_t a, float& v) { __try { v = *(volatile float*)a; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
static bool safeRead3(uintptr_t a, float* v) { __try { v[0] = ((volatile float*)a)[0]; v[1] = ((volatile float*)a)[1]; v[2] = ((volatile float*)a)[2]; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
static size_t scanRegionFov(const Region& r, const float* tv, int nt, std::vector<std::pair<uintptr_t, int>>& hits, size_t cap) {
    size_t found = 0;
    __try {
        const float* p = (const float*)r.base; size_t n = r.size / 4;
        for (size_t i = 0; i < n; i++) {
            float v = p[i];
            if (!(v > 0.2f && v < 180.f)) continue;
            for (int t = 0; t < nt; t++)
                if (fabsf(v - tv[t]) <= tv[t] * 2e-5f) { if (hits.size() < cap) hits.push_back({(uintptr_t)(p + i), t}); found++; break; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return found;
}
static size_t scanRegionPos(const Region& r, const float* pos, std::vector<uintptr_t>& hits, size_t cap) {
    size_t found = 0;
    __try {
        const float* p = (const float*)r.base; size_t n = r.size / 4;
        for (size_t i = 0; i + 2 < n; i++)
            if (fabsf(p[i] - pos[0]) < 0.05f && fabsf(p[i + 1] - pos[1]) < 0.05f && fabsf(p[i + 2] - pos[2]) < 0.05f) {
                if (hits.size() < cap) hits.push_back((uintptr_t)(p + i)); found++;
            }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return found;
}

// ---------------------------------------------------------------- 2/3. FOV and camera position finders
// Target value kinds derived from the projection (P[0] = x scale, P[5] = y scale).
static const char* kFovKinds[] = {"P5 (y scale)", "P0 (x scale)", "vFOV rad", "vFOV deg", "hFOV rad", "hFOV deg",
                                  "half vFOV rad", "half vFOV deg", "half hFOV rad", "half hFOV deg", "tan(half vFOV)", "tan(half hFOV)"};
static void fovTargets(float P0, float P5, float* t) {
    float v = 2 * atanf(1 / P5), h = 2 * atanf(1 / P0);
    t[0] = P5; t[1] = P0; t[2] = v; t[3] = XMConvertToDegrees(v); t[4] = h; t[5] = XMConvertToDegrees(h);
    t[6] = v / 2; t[7] = XMConvertToDegrees(v / 2); t[8] = h / 2; t[9] = XMConvertToDegrees(h / 2); t[10] = 1 / P5; t[11] = 1 / P0;
}
static std::mutex g_discMx;
static std::vector<std::pair<uintptr_t, int>> g_fovCands; static bool g_fovScanning, g_fovScanned; static float g_fovScanP5; static int g_fovChecks;
static std::vector<uintptr_t> g_posCands; static bool g_posScanning, g_posScanned; static int g_posChecks;
static float g_discP0, g_discP5, g_discPos[3]; static int g_stillFrames, g_fovStableFrames; static float g_lastP5ForStable;
static float g_prevPos[3];
static std::atomic<bool> g_watchBusy;

static void armWatch(uintptr_t addr, const char* what);

static void fovScanThread(float P0, float P5) {
    float tv[12]; fovTargets(P0, P5, tv);
    std::vector<std::pair<uintptr_t, int>> hits; hits.reserve(1 << 20);
    auto regs = writableRegions(); size_t total = 0, bytes = 0;
    for (auto& r : regs) { total += scanRegionFov(r, tv, 12, hits, 4000000); bytes += r.size; }
    std::lock_guard<std::mutex> lk(g_discMx);
    g_fovCands.swap(hits); g_fovScanning = false; g_fovScanned = true; g_fovScanP5 = P5;
    dlogf("FOV scan: %zu MB in %zu regions, %zu candidates (P0 %.5f P5 %.5f, vFOV %.3f deg)", bytes >> 20, regs.size(), total, P0, P5, tv[3]);
}
static void posScanThread(float x, float y, float z) {
    float pos[3] = {x, y, z};
    std::vector<uintptr_t> hits; hits.reserve(1 << 16);
    auto regs = writableRegions(); size_t total = 0;
    for (auto& r : regs) total += scanRegionPos(r, pos, hits, 200000);
    std::lock_guard<std::mutex> lk(g_discMx);
    g_posCands.swap(hits); g_posScanning = false; g_posScanned = true;
    dlogf("camera position scan: %zu candidates near (%.2f %.2f %.2f)", total, x, y, z);
}
static void recheckFov(float P0, float P5) {
    float tv[12]; fovTargets(P0, P5, tv);
    std::vector<std::pair<uintptr_t, int>> keep;
    for (auto& c : g_fovCands) { float v; if (safeReadF(c.first, v) && fabsf(v - tv[c.second]) <= tv[c.second] * 2e-4f) keep.push_back(c); }
    g_fovChecks++;
    dlogf("FOV recheck %d at vFOV %.3f deg: %zu -> %zu candidates", g_fovChecks, tv[3], g_fovCands.size(), keep.size());
    g_fovCands.swap(keep);
    if (g_fovCands.size() <= 40 && g_fovChecks >= 2) {
        for (auto& c : g_fovCands) { char b[96]; describeAddr(c.first, b, sizeof b); float v = 0; safeReadF(c.first, v); dlogf("   FOV candidate %s  kind=%s  value=%.6f", b, kFovKinds[c.second], v); }
        if (!g_fovCands.empty()) armWatch(g_fovCands[0].first, "FOV");
    }
}
static void recheckPos(const float* pos) {
    std::vector<uintptr_t> keep;
    for (auto a : g_posCands) { float v[3]; if (safeRead3(a, v) && fabsf(v[0] - pos[0]) < 0.02f && fabsf(v[1] - pos[1]) < 0.02f && fabsf(v[2] - pos[2]) < 0.02f) keep.push_back(a); }
    g_posChecks++;
    dlogf("camera position recheck %d at (%.2f %.2f %.2f): %zu -> %zu candidates", g_posChecks, pos[0], pos[1], pos[2], g_posCands.size(), keep.size());
    g_posCands.swap(keep);
    if (g_posCands.size() <= 40 && g_posChecks >= 2) {
        for (auto a : g_posCands) {
            char b[96]; describeAddr(a, b, sizeof b);
            // is it the translation row of a 4x4 (rows 0..2 = rotation 48 bytes before)?
            float m[12]; bool mat = true;
            for (int i = 0; i < 12; i++) if (!safeReadF(a - 48 + i * 4, m[i])) mat = false;
            float r0 = mat ? m[0] * m[0] + m[1] * m[1] + m[2] * m[2] : 0;
            dlogf("   camera position candidate %s  %s (row0 len %.3f; rot %.3f %.3f %.3f | %.3f %.3f %.3f | %.3f %.3f %.3f)", b,
                  mat && fabsf(r0 - 1) < 0.01f ? "looks like a 4x4 camera matrix" : "plain vector", mat ? m[0] : 0, mat ? m[1] : 0, mat ? m[2] : 0,
                  mat ? m[4] : 0, mat ? m[5] : 0, mat ? m[6] : 0, mat ? m[8] : 0, mat ? m[9] : 0, mat ? m[10] : 0);
        }
        dlogf("   (render camera this frame: row0 %.3f %.3f %.3f | row1 %.3f %.3f %.3f | row2 %.3f %.3f %.3f)", g_camVi[0], g_camVi[1], g_camVi[2],
              g_camVi[4], g_camVi[5], g_camVi[6], g_camVi[8], g_camVi[9], g_camVi[10]);
        if (!g_posCands.empty()) armWatch(g_posCands[0], "camera position");
    }
}

// Called every Present while discovery is on.
static void discoveryFrame() {
    if (!g_haveCam) return;
    float P0 = g_camP[0], P5 = g_camP[5]; float pos[3] = {g_camVi[12], g_camVi[13], g_camVi[14]};
    bool still = fabsf(pos[0] - g_prevPos[0]) < 1e-3f && fabsf(pos[1] - g_prevPos[1]) < 1e-3f && fabsf(pos[2] - g_prevPos[2]) < 1e-3f;
    g_stillFrames = still ? g_stillFrames + 1 : 0;
    memcpy(g_prevPos, pos, sizeof pos);
    g_fovStableFrames = fabsf(P5 - g_lastP5ForStable) < 1e-5f ? g_fovStableFrames + 1 : 0;
    g_lastP5ForStable = P5;
    std::lock_guard<std::mutex> lk(g_discMx);
    // FOV: first scan once the FOV has been steady for a moment; recheck each time it settles at a different value
    if (!g_fovScanned && !g_fovScanning && g_fovStableFrames > 30) { g_fovScanning = true; std::thread(fovScanThread, P0, P5).detach(); }
    if (g_fovScanned && !g_fovScanning && g_fovStableFrames == 20 && fabsf(P5 / g_fovScanP5 - 1) > 0.003f && g_fovCands.size() > 0 && g_fovChecks < 12) {
        recheckFov(P0, P5); g_fovScanP5 = P5;
    }
    // camera position: scan while the camera holds still, recheck each time it is still again somewhere else
    if (!g_posScanned && !g_posScanning && g_stillFrames > 30) { g_posScanning = true; memcpy(g_discPos, pos, sizeof pos); std::thread(posScanThread, pos[0], pos[1], pos[2]).detach(); }
    if (g_posScanned && !g_posScanning && g_stillFrames == 20 && g_posChecks < 12 && g_posCands.size() > 0) {
        float d = fabsf(pos[0] - g_discPos[0]) + fabsf(pos[1] - g_discPos[1]) + fabsf(pos[2] - g_discPos[2]);
        if (d > 0.5f) { recheckPos(pos); memcpy(g_discPos, pos, sizeof pos); }
    }
}

// ---------------------------------------------------------------- 4. hardware write watchpoints
static uintptr_t g_watchAddr; static const char* g_watchWhat;
static std::mutex g_watchMx; static std::vector<uintptr_t> g_watchRips;
static PVOID g_veh;
static LONG CALLBACK watchHandler(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    if (!(e->ContextRecord->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t rip = (uintptr_t)e->ContextRecord->Rip;  // instruction after the write
    {
        std::lock_guard<std::mutex> lk(g_watchMx);
        if (g_watchRips.size() < 64 && std::find(g_watchRips.begin(), g_watchRips.end(), rip) == g_watchRips.end()) g_watchRips.push_back(rip);
    }
    e->ContextRecord->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}
static void setDr0OnAllThreads(uintptr_t addr, bool on) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{sizeof te}; DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!th) continue;
        if (SuspendThread(th) != (DWORD)-1) {
            CONTEXT c{}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(th, &c)) {
                if (on) { c.Dr0 = addr; c.Dr7 = (c.Dr7 & ~0xF000Full) | 1ull | (1ull << 16) | (3ull << 18); }  // DR0 enabled, write, 4 bytes
                else { c.Dr0 = 0; c.Dr7 &= ~0xF0003ull; }
                SetThreadContext(th, &c);
            }
            ResumeThread(th);
        }
        CloseHandle(th);
    }
    CloseHandle(snap);
}
static void armWatch(uintptr_t addr, const char* what) {
    if (g_watchBusy.exchange(true)) return;
    g_watchAddr = addr; g_watchWhat = what;
    std::thread([addr, what] {
        if (!g_veh) g_veh = AddVectoredExceptionHandler(1, watchHandler);
        { std::lock_guard<std::mutex> lk(g_watchMx); g_watchRips.clear(); }
        char b[96]; describeAddr(addr, b, sizeof b);
        dlogf("watching writes to %s (%s) for 3 s", b, what);
        setDr0OnAllThreads(addr, true);
        Sleep(3000);
        setDr0OnAllThreads(addr, false);
        std::lock_guard<std::mutex> lk(g_watchMx);
        dlogf("writers of %s (%s): %zu", b, what, g_watchRips.size());
        for (auto r : g_watchRips) { char d[96]; describeAddr(r, d, sizeof d); dlogf("   write just before %s", d); }
        g_watchBusy = false;
    }).detach();
}

static void discoveryInit() {
    MODULEINFO mi{}; HMODULE exe = GetModuleHandleW(nullptr);
    if (GetModuleInformation(GetCurrentProcess(), exe, &mi, sizeof mi)) { g_exeBase = (uintptr_t)mi.lpBaseOfDll; g_exeEnd = g_exeBase + mi.SizeOfImage; }
    g_dlog = _wfopen((g_dir + L"JC3Reflex2_discovery.log").c_str(), L"w");
    dlogf("discovery on. exe base 0x%llX size 0x%llX", (unsigned long long)g_exeBase, (unsigned long long)(g_exeEnd - g_exeBase));
}

// ---------------------------------------------------------------- 5. which camera copy drives rendering?
// Finds 4x4 matrices in memory matching the current camera (rotation rows + position), then for each one
// briefly writes a copy rotated by +3 degrees of yaw (hammered from a worker thread so it wins against the
// game's own per-frame writes) and checks whether the rendered camera (constant buffer) follows.
// Requires the player to hold the mouse still for ~20 s. The screen may twitch during the test.
struct MatCand { uintptr_t addr; float m[16]; int layout; };  // layout 0: rows = camera axes (camera-to-world)
static std::vector<MatCand> g_matCands; static bool g_ctlScanning, g_ctlScanned, g_ctlDone; static size_t g_ctlIndex;
static std::atomic<bool> g_hammer; static std::atomic<uintptr_t> g_hammerAddr; static float g_hammerMat[16];
static float g_ctlYaw0; static int g_ctlFrames; static std::vector<std::pair<uintptr_t, float>> g_ctlResults;
static double g_ctlStillSince; static float g_ctlSaved[16];

static bool readMat(uintptr_t a, float* m) { __try { for (int i = 0; i < 16; i++) m[i] = ((volatile float*)a)[i]; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
static bool writeMat(uintptr_t a, const float* m) { __try { for (int i = 0; i < 16; i++) ((volatile float*)a)[i] = m[i]; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
static size_t scanRegionMat(const Region& r, const float* vi, std::vector<MatCand>& out) {
    size_t found = 0;
    __try {
        const float* p = (const float*)r.base; size_t n = r.size / 4;
        for (size_t i = 12; i + 4 <= n; i += 1) {
            if (fabsf(p[i] - vi[12]) > 0.3f || fabsf(p[i + 1] - vi[13]) > 0.3f || fabsf(p[i + 2] - vi[14]) > 0.3f) continue;
            const float* m = p + i - 12;   // candidate 4x4 with translation in row 3
            float d0 = m[0] * vi[0] + m[1] * vi[1] + m[2] * vi[2], d2 = m[8] * vi[8] + m[9] * vi[9] + m[10] * vi[10];
            float d0n = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
            if (fabsf(d0n - 1) < 0.01f && fabsf(fabsf(d0) - 1) < 0.01f && fabsf(fabsf(d2) - 1) < 0.01f && out.size() < 256) {
                MatCand c{(uintptr_t)m}; for (int k = 0; k < 16; k++) c.m[k] = m[k];
                c.layout = (d0 > 0 ? 0 : 1) | (d2 > 0 ? 0 : 2);
                out.push_back(c); found++;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return found;
}
static void ctlScanThread() {
    float vi[16]; memcpy(vi, g_camVi, 64);
    std::vector<MatCand> c;
    for (auto& r : writableRegions()) scanRegionMat(r, vi, c);
    std::lock_guard<std::mutex> lk(g_discMx);
    g_matCands.swap(c); g_ctlScanning = false; g_ctlScanned = true; g_ctlIndex = 0;
    dlogf("camera-control test: %zu camera-like 4x4 matrices found", g_matCands.size());
    for (auto& m : g_matCands) { char b[96]; describeAddr(m.addr, b, sizeof b); dlogf("   %s layout %d", b, m.layout); }
}
static void hammerThread() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    while (true) {
        uintptr_t a = g_hammerAddr.load();
        if (a) writeMat(a, g_hammerMat);
        else Sleep(1);
        if (!g_hammer) break;
        YieldProcessor();
    }
}
// Called every Present (render thread) while discovery is on.
static void cameraControlFrame() {
    if (g_ctlDone || !g_haveCam) return;
    float yaw, pitch; yawPitchOf(g_camVi, yaw, pitch);
    double t = nowMs();
    if (!g_ctlScanned) {
        // wait for a still camera
        if (g_stillFrames < 60 || g_ctlScanning) return;
        g_ctlScanning = true; std::thread(ctlScanThread).detach();
        return;
    }
    if (g_ctlIndex >= g_matCands.size()) {
        g_hammerAddr = 0; g_hammer = false; g_ctlDone = true;
        dlogf("camera-control test finished:");
        for (auto& r : g_ctlResults) { char b[96]; describeAddr(r.first, b, sizeof b); dlogf("   %s -> render yaw moved %+.2f deg%s", b, r.second, fabsf(fabsf(r.second) - 3.f) < 1.f ? "   <== DRIVES RENDERING" : ""); }
        for (auto& r : g_ctlResults) if (fabsf(fabsf(r.second) - 3.f) < 1.f) { armWatch(r.first + 48, "render camera position (driving copy)"); break; }
        return;
    }
    if (!g_hammer) { g_hammer = true; std::thread(hammerThread).detach(); }
    MatCand& c = g_matCands[g_ctlIndex];
    if (g_ctlFrames == 0) {
        // the mouse must be still; skip ahead if the camera is moving on its own
        if (g_stillFrames < 10) return;
        float cur[16]; if (!readMat(c.addr, cur)) { g_ctlResults.push_back({c.addr, NAN}); g_ctlIndex++; return; }
        // rotate the stored rows by +3 deg around world up, keep the position
        XMMATRIX M = XMLoadFloat4x4((XMFLOAT4X4*)cur);
        XMVECTOR pos = M.r[3]; M.r[3] = XMVectorSet(0, 0, 0, 1);
        M = M * XMMatrixRotationY(XMConvertToRadians(3.f)); M.r[3] = pos;
        XMStoreFloat4x4((XMFLOAT4X4*)g_hammerMat, M); memcpy(g_ctlSaved, cur, 64);
        g_ctlYaw0 = yaw; g_hammerAddr = c.addr;
    }
    g_ctlFrames++;
    if (g_ctlFrames == 12) {
        float moved = XMConvertToDegrees(wrapPi(yaw - g_ctlYaw0));
        g_ctlResults.push_back({c.addr, moved});
        g_hammerAddr = 0; Sleep(1); writeMat(c.addr, g_ctlSaved);   // put the original back
    }
    if (g_ctlFrames >= 30) { g_ctlFrames = 0; g_ctlIndex++; }   // let the game restore it before the next test
}

// ---------------------------------------------------------------- 6. camera trace (read-only)
// Started by a file JC3Reflex2_trace.txt next to the game. Finds every copy of the camera's rotation in writable
// memory (as the world matrix Vi or the view matrix V, rows or columns), then watches each for 250 ms with a
// hardware write watchpoint and logs every distinct writing instruction with its call stack. Writes nothing.
struct TraceHit { uintptr_t rip; uintptr_t stack[12]; int n; DWORD tid; };
static std::vector<TraceHit> g_traceHits; static std::mutex g_traceMx;
static int captureStackFrom(CONTEXT c, uintptr_t* out, int max) {
    int n = 0;
    for (; n < max; n++) {
        out[n] = (uintptr_t)c.Rip;
        DWORD64 imageBase = 0; PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
        if (!fe) { if (!c.Rsp) break; c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; }   // leaf function
        else { PVOID hd; DWORD64 ef; RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, fe, &c, &hd, &ef, nullptr); }
        if (!c.Rip) { n++; break; }
    }
    return n;
}
static int captureStackSafe(CONTEXT* c, uintptr_t* out, int max) { __try { return captureStackFrom(*c, out, max); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; } }
static LONG CALLBACK traceHandler(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    if (!(e->ContextRecord->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t rip = (uintptr_t)e->ContextRecord->Rip;
    bool have = false;
    { std::lock_guard<std::mutex> lk(g_traceMx); for (auto& h : g_traceHits) if (h.rip == rip) { have = true; break; } }
    if (!have) {
        TraceHit h{}; h.rip = rip; h.tid = GetCurrentThreadId();
        h.n = captureStackSafe(e->ContextRecord, h.stack, 12);
        std::lock_guard<std::mutex> lk(g_traceMx); if (g_traceHits.size() < 16) g_traceHits.push_back(h);
    }
    e->ContextRecord->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}
static size_t scanRegionTriples(const Region& r, const float (*pat)[3], int npat, std::vector<std::pair<uintptr_t, int>>& out) {
    size_t found = 0;
    __try {
        const float* p = (const float*)r.base; size_t n = r.size / 4;
        for (size_t i = 0; i + 3 <= n; i++)
            for (int k = 0; k < npat; k++)
                if (fabsf(p[i] - pat[k][0]) < 1e-5f && fabsf(p[i + 1] - pat[k][1]) < 1e-5f && fabsf(p[i + 2] - pat[k][2]) < 1e-5f && out.size() < 300) { out.push_back({(uintptr_t)(p + i), k}); found++; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return found;
}
static std::atomic<bool> g_traceRunning;
static void traceThread() {
    static const char* kinds[] = {"Vi row0 (world matrix, row major)", "V row0 (view matrix, row major)"};
    float pat[2][3] = {{g_camVi[0], g_camVi[1], g_camVi[2]}, {g_camV[0], g_camV[1], g_camV[2]}};
    std::vector<std::pair<uintptr_t, int>> hits;
    for (auto& r : writableRegions()) scanRegionTriples(r, pat, 2, hits);
    dlogf("camera trace: %zu copies of the camera rotation found (V row0 %.5f %.5f %.5f)", hits.size(), pat[1][0], pat[1][1], pat[1][2]);
    PVOID veh = AddVectoredExceptionHandler(1, traceHandler);
    for (auto& h : hits) {
        { std::lock_guard<std::mutex> lk(g_traceMx); g_traceHits.clear(); }
        setDr0OnAllThreads(h.first, true);
        Sleep(250);
        setDr0OnAllThreads(h.first, false);
        char b[96]; describeAddr(h.first, b, sizeof b);
        std::lock_guard<std::mutex> lk(g_traceMx);
        dlogf("%s [%s]: %zu writers", b, kinds[h.second], g_traceHits.size());
        for (auto& w : g_traceHits) {
            std::string line;
            for (int i = 0; i < w.n; i++) { char d[96]; describeAddr(w.stack[i], d, sizeof d); line += i ? " <- " : "   "; line += d; }
            dlogf("%s", line.c_str());
        }
    }
    RemoveVectoredExceptionHandler(veh);
    dlogf("camera trace done");
    g_traceRunning = false;
}
static void traceFrame() {   // called every present
    static double lastCheck; double t = nowMs();
    if (g_traceRunning || t - lastCheck < 500) return;
    lastCheck = t;
    std::wstring f = g_dir + L"JC3Reflex2_trace.txt";
    if (GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES || !g_haveCam) return;
    DeleteFileW(f.c_str());
    if (!g_dlog) discoveryInit();
    g_traceRunning = true;
    std::thread(traceThread).detach();
}

// ---------------------------------------------------------------- 7. view-setup probe (read-only)
// JustCause3.exe+0x187430 sets up one render view (rcx) from a camera object (rdx); it runs once per render pass.
// Started by JC3Reflex2_viewprobe.txt: hooks it for ~10 frames, counts calls and distinct cameras, and searches
// the first camera object and its render view for the camera's matrices (V, Vi, VP rows/columns, position).
using PFN_SetupView = void(__fastcall*)(void*, void*);
static PFN_SetupView oSetupView; static void* g_setupViewTarget;
static std::atomic<int> g_vpCalls; static std::mutex g_vpMx; static std::vector<std::pair<void*, int>> g_vpCams; static std::vector<void*> g_vpViews;
static std::atomic<bool> g_vpOn; static uint8_t g_vpCamDump[0x1000], g_vpViewDump[0x1000]; static bool g_vpDumped; static void* g_vpCamPtr; static void* g_vpViewPtr;
static bool safeCopy(void* dst, const void* src, size_t n) { __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
static DWORD g_renderTid;
static void __fastcall hkSetupView(void* view, void* cam) {
    oSetupView(view, cam);
    g_renderTid = GetCurrentThreadId();
    if (!g_vpOn) return;
    g_vpCalls++;
    std::lock_guard<std::mutex> lk(g_vpMx);
    bool found = false; for (auto& c : g_vpCams) if (c.first == cam) { c.second++; found = true; }
    if (!found && g_vpCams.size() < 32) g_vpCams.push_back({cam, 1});
    if (std::find(g_vpViews.begin(), g_vpViews.end(), view) == g_vpViews.end() && g_vpViews.size() < 128) g_vpViews.push_back(view);
    if (!g_vpDumped && cam) { g_vpDumped = safeCopy(g_vpCamDump, cam, sizeof g_vpCamDump) && safeCopy(g_vpViewDump, view, sizeof g_vpViewDump); g_vpCamPtr = cam; g_vpViewPtr = view; }
}
static void vpSearch(const char* what, const uint8_t* buf, size_t bytes) {
    surveyPrepare();   // V, Vi, P, VP, inverses: rows and columns, and the camera position
    const float* f = (const float*)buf; size_t n = bytes / 4;
    std::string hits;
    for (size_t j = 0; j + 3 <= n; j++)
        for (auto& sv : g_surveyVecs) {
            int len = std::isnan(sv.v[3]) ? 3 : 4; if (j + len > n) continue;
            bool ok = true;
            for (int k = 0; k < len && ok; k++) { float a = f[j + k], b = sv.v[k]; ok = fabsf(a - b) <= 1e-4f + 2e-3f * fabsf(b); }
            if (ok) { char t[64]; snprintf(t, 64, " [0x%zX: %s]", j * 4, sv.name); hits += t; }
        }
    dlogf("%s:%s", what, hits.empty() ? " no camera matrices" : hits.c_str());
}
static void viewProbeFrame() {   // called every present
    static int frames; static double lastCheck; double t = nowMs();
    if (g_vpOn) {
        if (++frames < 10) return;
        g_vpOn = false; MH_DisableHook(g_setupViewTarget);
        std::lock_guard<std::mutex> lk(g_vpMx);
        dlogf("view probe: %d SetupView calls in 10 frames, %zu distinct render views, %zu distinct cameras", g_vpCalls.load(), g_vpViews.size(), g_vpCams.size());
        for (auto& c : g_vpCams) { char b[96]; describeAddr((uintptr_t)c.first, b, sizeof b); dlogf("   camera %s: %d calls", b, c.second); }
        if (g_vpDumped) {
            char b[96]; describeAddr((uintptr_t)g_vpCamPtr, b, sizeof b); dlogf("first camera object %s", b);
            vpSearch("camera object (0x1000 bytes)", g_vpCamDump, sizeof g_vpCamDump);
            vpSearch("its render view (0x1000 bytes)", g_vpViewDump, sizeof g_vpViewDump);
            FILE* f = _wfopen((g_dir + L"JC3Reflex2_camobj.bin").c_str(), L"wb"); if (f) { fwrite(g_vpCamDump, 1, sizeof g_vpCamDump, f); fwrite(g_vpViewDump, 1, sizeof g_vpViewDump, f); fwrite(g_camV, 4, 16, f); fwrite(g_camVi, 4, 16, f); fwrite(g_camP, 4, 16, f); fclose(f); }
        }
        if (g_vpDumped && !g_traceRunning) {
            g_traceRunning = true; uintptr_t cam = (uintptr_t)g_vpCamPtr;
            std::thread([cam] {
                static const int offs[] = {0x14, 0x54, 0x94, 0xD4, 0x214, 0x2D4, 0x394, 0x5C8, 0x7E0, 0x560};
                PVOID veh = AddVectoredExceptionHandler(1, traceHandler);
                for (int o : offs) {
                    { std::lock_guard<std::mutex> lk(g_traceMx); g_traceHits.clear(); }
                    setDr0OnAllThreads(cam + o, true); Sleep(400); setDr0OnAllThreads(cam + o, false);
                    std::lock_guard<std::mutex> lk(g_traceMx);
                    dlogf("camera object +0x%X: %zu writers", o, g_traceHits.size());
                    for (auto& w : g_traceHits) {
                        std::string line;
                        for (int i = 0; i < w.n; i++) { char d[96]; describeAddr(w.stack[i], d, sizeof d); line += i ? " <- " : "   "; line += d; }
                        dlogf("%s   (thread %lu%s)", line.c_str(), w.tid, w.tid == g_renderTid ? ", the render thread" : "");
                    }
                }
                RemoveVectoredExceptionHandler(veh);
                dlogf("camera object watch done");
                g_traceRunning = false;
            }).detach();
        }
        dlogf("view probe done");
        return;
    }
    if (t - lastCheck < 500 || !g_haveCam) return;
    lastCheck = t;
    std::wstring fl = g_dir + L"JC3Reflex2_viewprobe.txt";
    if (GetFileAttributesW(fl.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    DeleteFileW(fl.c_str());
    if (!g_dlog) discoveryInit();
    if (!g_setupViewTarget) {
        g_setupViewTarget = (void*)(g_exeBase + 0x187430);
        const uint8_t expect[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10};   // mov [rsp+8],rbx; mov [rsp+10h],rsi
        if (memcmp(g_setupViewTarget, expect, sizeof expect) != 0) { dlogf("view probe: SetupView bytes differ (another game version?), not hooked"); g_setupViewTarget = nullptr; return; }
        if (MH_CreateHook(g_setupViewTarget, (void*)hkSetupView, (void**)&oSetupView) != MH_OK) { dlogf("view probe: hook failed"); g_setupViewTarget = nullptr; return; }
    }
    { std::lock_guard<std::mutex> lk(g_vpMx); g_vpCams.clear(); g_vpViews.clear(); g_vpDumped = false; }
    g_vpCalls = 0; frames = 0; g_vpOn = true;
    MH_EnableHook(g_setupViewTarget);
    dlogf("view probe started");
}

// ---------------------------------------------------------------- 8. draw-ahead hook test
// The game hands its camera to the renderer once per frame: JustCause3.exe+0xC47D8 copies 0x5B0 bytes of the game
// camera into a render-only camera object and then calls +0xB3B80(renderCam, 1), which applies the projection jitter
// and rebuilds the view-projection matrices from the view matrices. Turning the render copy's world and view
// matrices just before that call turns everything the frame draws, while the game's own camera is left alone.
// Test, started by JC3Reflex2_datest.txt holding a yaw in degrees: dumps the hudless frame unturned, then turned.
using PFN_CamFinalize = void(__fastcall*)(void*, char);
static PFN_CamFinalize oCamFinalize; static void* g_camFinalizeTarget; static uintptr_t g_handoverRet;
static std::atomic<float> g_daTestYawRad{0};
static std::atomic<int> g_daHandovers;
static void turnRenderCamera(uint8_t* cam, float yaw, float pitch, const float* pivotW) {
    // world matrices: rows right, up, forward, position (row-vector convention); turned about the world's up axis
    // by yaw and about the camera's right axis by pitch, around pivotW (the camera position when null)
    const int worldOffs[] = {0x14, 0x54, 0x94, 0xD4};
    XMFLOAT4X4 w0; memcpy(&w0, cam + 0x14, 64);
    XMVECTOR piv = pivotW ? XMVectorSet(pivotW[0], pivotW[1], pivotW[2], 1) : XMVectorSet(w0._41, w0._42, w0._43, 1);
    XMVECTOR right = XMVector3Normalize(XMVectorSet(w0._11, w0._12, w0._13, 0));
    XMMATRIX R = XMMatrixRotationAxis(right, pitch) * XMMatrixRotationY(yaw);
    XMMATRIX T = XMMatrixTranslationFromVector(XMVectorNegate(piv)) * R * XMMatrixTranslationFromVector(piv);
    for (int o : worldOffs) { XMFLOAT4X4 m; memcpy(&m, cam + o, 64); XMStoreFloat4x4(&m, XMLoadFloat4x4(&m) * T); memcpy(cam + o, &m, 64); }
    // view matrices: V' = Tinv * V
    XMMATRIX Ti = XMMatrixInverse(nullptr, T);
    const int viewOffs[] = {0x214, 0x2D4, 0x394};
    for (int o : viewOffs) { XMFLOAT4X4 m; memcpy(&m, cam + o, 64); XMStoreFloat4x4(&m, Ti * XMLoadFloat4x4(&m)); memcpy(cam + o, &m, 64); }
}
static void __fastcall hkCamFinalize(void* cam, char flag) {
    if ((uintptr_t)_ReturnAddress() == g_handoverRet) {
        g_daHandovers++;
        float y = g_daTestYawRad.load();
        if (y != 0) turnRenderCamera((uint8_t*)cam, y, 0, nullptr);
        else drawAheadAtHandover((uint8_t*)cam);
    }
    oCamFinalize(cam, flag);
}
static bool installCamFinalizeHook() {
    if (g_camFinalizeTarget) return true;
    if (!g_exeBase) { MODULEINFO mi{}; if (GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &mi, sizeof mi)) { g_exeBase = (uintptr_t)mi.lpBaseOfDll; g_exeEnd = g_exeBase + mi.SizeOfImage; } }
    uint8_t* f = (uint8_t*)(g_exeBase + 0xB3B80); uint8_t* call = (uint8_t*)(g_exeBase + 0xC47E2);
    const uint8_t fx[] = {0x40, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x0F, 0xB6, 0x81, 0x5E, 0x05, 0x00, 0x00};   // push rsi; sub rsp,20h; movzx eax,[rcx+55Eh]
    const uint8_t cx[] = {0xE8};
    if (memcmp(f, fx, sizeof fx) || memcmp(call, cx, 1) || (uintptr_t)(call + 5 + *(int32_t*)(call + 1)) != (uintptr_t)f) { logf("draw-ahead: the game's camera hand-over code is not where expected (another game version?)"); return false; }
    g_handoverRet = (uintptr_t)(call + 5);
    if (MH_CreateHook(f, (void*)hkCamFinalize, (void**)&oCamFinalize) != MH_OK || MH_EnableHook(f) != MH_OK) { logf("draw-ahead: hook failed"); return false; }
    g_camFinalizeTarget = f;
    logf("draw-ahead: camera hand-over hooked");
    return true;
}
static void drawAheadTestFrame() {   // every present
    static int phase, frames; static float angle; static double lastCheck; double t = nowMs();
    if (phase == 0) {
        if (t - lastCheck < 500) return; lastCheck = t;
        std::wstring fl = g_dir + L"JC3Reflex2_datest.txt";
        FILE* f = _wfopen(fl.c_str(), L"r"); if (!f) return;
        angle = 4; if (fscanf(f, "%f", &angle) != 1) angle = 4; fclose(f); DeleteFileW(fl.c_str());
        if (!installCamFinalizeHook()) return;
        phase = 1; frames = 0; g_daHandovers = 0;
        return;
    }
    if (++frames < 5) return;
    if (phase == 1) { dumpTexture(g_hudless, L"JC3Reflex2_da_0.bmp"); g_daTestYawRad = angle * 0.01745329f; phase = 2; frames = 0; return; }
    if (phase == 2) { dumpTexture(g_hudless, L"JC3Reflex2_da_1.bmp"); float yaw, pitch; yawPitchOf(g_camVi, yaw, pitch);
        logf("draw-ahead test: %.1f deg, %d hand-overs in 10 frames, constant-buffer yaw now %.3f deg", angle, g_daHandovers.load(), yaw * 57.29578f);
        g_daTestYawRad = 0; phase = 3; frames = 0; return; }
    if (phase == 3) { float yaw, pitch; yawPitchOf(g_camVi, yaw, pitch); logf("draw-ahead test: back to 0, constant-buffer yaw %.3f deg", yaw * 57.29578f); dumpTexture(g_hudless, L"JC3Reflex2_da_2.bmp"); phase = 0; }
}
