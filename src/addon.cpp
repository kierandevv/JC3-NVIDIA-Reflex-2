// ReShade add-on entry: ReShade owns the device, the swap chain and Present; the mod's work (jc3reflex2.cpp) is
// called from ReShade's events. Kept apart from jc3reflex2.cpp because ReShade's header checks the ImGui version
// and the mod draws its counter with its own ImGui.
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <reshade.hpp>

void jc3Init(HMODULE h, bool reshadeHost);
void jc3Shutdown();
void jc3Device(ID3D11Device* dev, ID3D11DeviceContext* ctx);
void jc3Swapchain(IDXGISwapChain* sc);
void jc3SwapchainReleasing(IDXGISwapChain* sc);
void jc3PresentBefore(IDXGISwapChain* sc, UINT flags);
void jc3PresentAfter(IDXGISwapChain* sc, UINT flags);

extern "C" __declspec(dllexport) const char* NAME = "JC3 Reflex 2 Frame Warp";
extern "C" __declspec(dllexport) const char* DESCRIPTION = "NVIDIA Reflex 2 Frame Warp and Reflex Low Latency for Just Cause 3.";

static void on_init_device(reshade::api::device* device) {
    if (device->get_api() != reshade::api::device_api::d3d11) return;
    auto* dev = reinterpret_cast<ID3D11Device*>(device->get_native());
    ID3D11DeviceContext* ctx = nullptr; dev->GetImmediateContext(&ctx);
    if (ctx) { ctx->Release(); jc3Device(dev, ctx); }   // the device keeps its context alive
}
static IDXGISwapChain* native(reshade::api::swapchain* sc) {
    if (sc->get_device()->get_api() != reshade::api::device_api::d3d11) return nullptr;
    return reinterpret_cast<IDXGISwapChain*>(sc->get_native());
}
static void on_init_swapchain(reshade::api::swapchain* sc, bool) { if (auto* s = native(sc)) jc3Swapchain(s); }
static void on_destroy_swapchain(reshade::api::swapchain* sc, bool) { if (auto* s = native(sc)) jc3SwapchainReleasing(s); }
static void on_present(reshade::api::command_queue*, reshade::api::swapchain* sc, const reshade::api::rect*, const reshade::api::rect*, uint32_t, const reshade::api::rect*) {
    if (auto* s = native(sc)) jc3PresentBefore(s, 0);
}
static void on_finish_present(reshade::api::command_queue*, reshade::api::swapchain* sc) {
    if (auto* s = native(sc)) jc3PresentAfter(s, 0);
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        if (!reshade::register_addon(h)) return FALSE;
        jc3Init(h, true);
        reshade::register_event<reshade::addon_event::init_device>(on_init_device);
        reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
        reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
        reshade::register_event<reshade::addon_event::present>(on_present);
        reshade::register_event<reshade::addon_event::finish_present>(on_finish_present);
    } else if (reason == DLL_PROCESS_DETACH) {
        jc3Shutdown();
        reshade::unregister_addon(h);
    }
    return TRUE;
}
