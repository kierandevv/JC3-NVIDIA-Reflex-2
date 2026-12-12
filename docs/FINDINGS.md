# Bringing NVIDIA Reflex 2 (Frame Warp) to a game that doesn't support it

Findings from building it into Just Cause 3, written so the approach can be carried to another game. Everything game-specific is marked **(JC3)**; for a new game you'll have to find the equivalent yourself. The working code is in `src/jc3reflex2.cpp` (ReShade glue in `src/addon.cpp`, investigation tools in `src/discovery.inl`).

Credit: built on [reflex2-warp-lab](https://github.com/chasmlol/reflex2-warp-lab) (how to drive NVIDIA's runtime outside a game that ships it) and [reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade) (D3D12/Cyberpunk, draw-ahead idea).

---

## 1. What Frame Warp is, and what you need to feed it

Reflex 2 Frame Warp takes a finished frame and re-projects it, using its depth buffer, to a newer camera orientation just before it's shown. The newer orientation comes from the mouse. Turning then feels as if the game had much less latency. The cost: when the view shifts, scenery that was hidden (behind near objects, beyond the screen edge) is uncovered and has to be filled somehow. **Everything visible that goes wrong (ghosting, smearing, holes, tearing) is a consequence of how large the warp is and how the holes are filled.** The single most important goal is to keep the warp small.

Per frame the runtime needs:

| Input | What it is | Notes |
|---|---|---|
| Hudless colour | the 3D scene **before** the HUD/UI is drawn | Warping the HUD makes it swim. Capture the frame between the last 3D pass and the first UI draw |
| Depth | full-resolution depth matching that colour | The runtime couldn't read a typeless D32S8 directly; convert to R32_FLOAT with a compute shader |
| Rendered camera | world→view and view→clip of the frame as it was drawn | Must be **exactly** the matrices the frame was rendered with, including any camera change you made (see draw-ahead) |
| Target camera | world→view and view→clip to warp to | Rendered camera turned by the mouse movement since the frame's camera was taken |
| Optional no-warp mask | R8, pixels not to move | Used for the third-person character |
| Output | texture the size of the swap chain | Then composite the HUD back on top |

## 2. NVIDIA's runtime (`nvngx_latewarp.dll`)

- The DLL isn't public. It ships with THE FINALS (v310.7.0 was used here); the user copies it from their own install. Don't redistribute it.
- It runs through NGX. The game here is D3D11 and the runtime works on D3D11 directly:
  - `NVSDK_NGX_D3D11_Init(appId, logDir, device, &common, NVSDK_NGX_Version_API)`, with `common.PathListInfo` pointing at the folder holding the DLL. An arbitrary application id worked.
  - Feature id: `NVSDK_NGX_Feature_Reserved15`. Check `NVSDK_NGX_D3D11_GetFeatureRequirements` first.
  - `CreateFeature` with `Latewarp.Output.Width/Height`. Recreate it on resize.
- Parameters set on every evaluate (names exact):
  - `Latewarp.HudlessColor`, `Depth`, `Output`
  - `Latewarp.Backbuffer` = null, `Latewarp.UIColorAlpha` = null (we composite the UI ourselves), `MotionVectors` = null
  - `Latewarp.NoWarpMask` (optional)
  - `Latewarp.WorldToViewMatrix`, `Latewarp.ViewToClipMatrix` = **target** camera
  - `Latewarp.PrevRenderedWorldToViewMatrix`, `Latewarp.PrevRenderedViewToClipMatrix` = **rendered** camera
  - `Latewarp.DepthInverted` = 1 for reversed-Z
  - `Latewarp.IsRenderedFrame` = 0, `Latewarp.EvalFlags` = 0, `Latewarp.UsePremultiplyUIAlpha` = 0, `Latewarp.FrameID` = incrementing
- **Gather vs scatter path.** Below roughly 2° between the two cameras, the runtime switches to a "gather" kernel that samples depth at the *output* pixel. Next to thin near objects (poles, ropes, the character's edges) that drags background by the near object's depth and leaves bands of displaced scenery. The fix: fold a 10° rotation into the target view and cancel it in the target projection. Clip space (world × V × P) is unchanged, so the warp is identical, but the runtime takes its depth-tested scatter path. See `ngxEvaluate`.
- Matrices are row-major, row-vector (DirectXMath) convention in this code. Getting a transpose or handedness wrong shows as the warp going the wrong way or scaling oddly; test with a fixed known rotation first.

## 3. Reflex Low Latency (NVAPI)

- `NvAPI_D3D_SetSleepMode` (low latency on, optional FPS cap through `minimumIntervalUs`), `NvAPI_D3D_Sleep` once per frame before the game starts simulating, and latency markers via `NvAPI_D3D_SetLatencyMarker`: SIMULATION_START/END, RENDERSUBMIT_START/END, PRESENT_START/END, INPUT_SAMPLE. `NvAPI_D3D_GetLatency` gives the numbers for an overlay.
- An FPS cap through Reflex is better than an external limiter, because Reflex waits *before* the game samples input. When display-rate warp is on (section 8), pace frames yourself and leave Reflex's `minimumIntervalUs` at 0; otherwise Reflex just sleeps the time the extra presents need.

## 4. Hooking: ReShade add-on vs ASI

- The mod started as an ASI (MinHook on `IDXGISwapChain::Present`, `ID3D11DeviceContext` vtable). It was moved to a **ReShade add-on** (ReShade 6.8+, the "full add-on support" build, installed as `dxgi.dll`). ReShade gives clean events: `init_device`, `init_swapchain`, `destroy_swapchain`, `present`, `finish_present`, and handles overlays and other injectors.
- Context hooks (OMSetRenderTargets, Draw*, Map/Unmap, UpdateSubresource) are still installed with MinHook on the native context's vtable. ReShade's own events for those exist too, but the vtable hooks were already proven.
- ReShade's `reshade_overlay.hpp` requires a specific Dear ImGui version (1.92.5 for ReShade 6.8). If the mod uses its own ImGui, put the ReShade glue in a separate translation unit (`addon.cpp`) so the two never meet.
- Extra presents (display-rate warp, below) must call the *real* Present (vtable slot 8), not go back through ReShade.

## 5. Finding what you need inside the game

### 5.1 Hudless colour and depth

- Hook `OMSetRenderTargets`. Watch for the last 3D pass writing the backbuffer; the next binding is the UI. **(JC3)** SMAA's final pass draws the scene into the backbuffer; the following bind (backbuffer + depth) is the UI pass, and the DSV bound there is the scene depth.
- Copy the backbuffer at that moment (hudless), convert depth to R32F, and copy stencil too if you need it, since the game may clear it right after.
- Later, the UI can be reconstructed as (final − hudless) where they differ, and composited back over the warped scene.

### 5.2 The camera

- First find the camera constant buffer: hook `Map/Unmap` and `UpdateSubresource`, and look for a buffer holding something that looks like a view matrix (orthonormal 3×3, plausible translation) and a projection. **(JC3)** A 256-byte CB with P@0, V@64, Vi@128 (inverse view). Right-handed, reversed-Z, infinite far plane.
- **The camera is often baked into hundreds of per-draw constant buffers** (**(JC3)** ~900 per frame), so you can't change the rendered camera by patching a CB on the GPU. If you want to change what's rendered (draw-ahead, below), find the CPU-side handover.
- Finding the CPU handover: put hardware watchpoints on the camera memory and walk the stack (`RtlVirtualUnwind`), or hook candidate functions found by disassembly. Use the binary's `.pdata` unwind table to find function bounds; full decompilers (Ghidra) can take very long on a 50 MB executable. `capstone` + `pefile` is enough. **(JC3)** `JustCause3.exe+0xC47D8` memcpy's the game camera into a render-only copy (`renderCam = this+0x170`, 0x5B0 bytes) and calls `+0xB3B80(renderCam, 1)`, which applies jitter and computes view×projection. The call's return address `+0xC47E7` identifies the main camera; other callers exist.
- **Find the previous-frame camera slots.** Games keep last frame's view/world for TAA, motion vectors, temporal shadows and similar. **(JC3)** `+0xC3046`: before updating, the camera copies view 0x2D4→0x394, projection 0x294→0x354, view×projection 0x314→0x3D4 and world 0x54→0x14. If you modify the camera, these slots must hold *what the previous frame was actually rendered with* (see 7.3).
- Always verify the bytes of anything you hook at runtime (the prologue and the call target), and refuse to hook if they differ. Game patches move code.

### 5.3 Mouse input

- Find how the game reads the mouse. **(JC3)** DirectInput8 `GetDeviceState` on a mouse device, polled at only **30 Hz** (`cb == sizeof(DIMOUSESTATE2)` = 20).
- Hook it at the device vtable, early: create your own probe DI mouse device to get the vtable, then hook `GetDeviceState`/`GetDeviceData`. Adopt the game's device when it reads.
- Read the raw mouse yourself at a high rate too (raw input or your own DI device), so the warp knows the hand position between game polls.
- **The game doesn't turn the camera instantly.** **(JC3)** Each poll's counts are turned over ~25–33 ms, starting ~8 ms after the poll (camera smoothing). The warp target must model this: target = rendered camera + (counts the game has not been given yet) + (the part of already-given batches the camera hasn't turned yet). Getting this wrong is the main cause of over/under-warping and of bounce when the mouse stops.
- Sensitivity (radians per count, yaw and pitch) must be known exactly. **(JC3)** ≈ −0.0013 rad/count on both axes. Calibrate it by regressing camera movement on modelled input over 50 ms windows, **only** while the camera follows the mouse. Menus, maps, cutscenes and title screens read the mouse but don't turn the camera; calibrating there pulled the estimate to ~0. Guard with a plausibility range and a "did it follow" check, and sanitise saved values on load.

## 6. Third-person specifics

- In first person the camera rotates about its own position. **In third person it orbits a pivot near the character**, so the warp must rotate the camera around that pivot, not in place. Learn the pivot from the game camera's motion (position change vs rotation change). **(JC3)** It sits ~3.6–3.9 m in front of the camera, slightly to one side.
- The character mustn't be warped like scenery (it moves with the camera). Mask it with a no-warp mask. **(JC3)** The stencil buffer tags movable objects with bit 0x10: skin 0x52, clothes 0x72, gear/parachute/grapple and vehicles 0x12. The player is every tagged pixel *connected* to the character near the screen centre (other tagged objects are scenery). Grow the mask a few pixels around the body, but not around thin gear lines, or bands of background freeze along them.
- Holes uncovered around the character and at the edges: fill from the **previous rendered frame**, reprojected with its own depth and camera and depth-checked. Only where that fails, in-paint from neighbours. Keep a ring of previous frames (colour, depth, stencil and camera).

## 7. Keeping the warp small: draw-ahead

This is the most important part. Every degree of warp uncovers scenery and creates artifacts. At 60 fps with a 30 Hz mouse poll, plain warping needs about 2° on average and over 6° at the 99th percentile during fast turns.

### 7.1 Don't feed the game predicted input

The first attempt ("look-ahead") fed the game extra, predicted mouse counts so it rendered ahead, then paid them back later. It changes the player's real aim, it bounces when the mouse stops (predicted counts get repaid), and its errors feed back into the next frame. Avoid it.

### 7.2 Turn only the render copy of the camera

At the CPU handover (5.2), turn **only the renderer's copy** of the camera to where the hand is expected to be when the frame is shown. The game's own camera, aim and simulation are untouched. **(JC3)** Rotate the world matrices and views of the render copy about the orbit pivot by a turn T; the game then renders everything (geometry, lighting, shadows) from the turned camera. Tested at a fixed 4°: the whole frame turned consistently, without holes.

- Turn = sensitivity × (counts not yet given to the game) + (the part of the newest batch the game camera hasn't turned yet). **Don't add hand speed × (handover→present time)**: measured on a recording, it overshot. The warp left over ran *opposite* to the turn (mean 1.64°); without that term, about 0.7°.
- Remember each turn together with the view matrix it produced (a small ring). At present, find which turn the presented frame was drawn with by matching the view. **(JC3)** The game presents the camera handed over one frame earlier (~17 ms at 60 fps), so the latest turn isn't the one being shown. Matching was 100% reliable using rows 0 and 2 of the view with 2e-4 tolerance.
- The warp then goes from the **turned** rendered camera to the target. The game camera (un-turned) is what input modelling, pivot learning and calibration must use.
- Clamp the turn (**(JC3)** 12°, pitch kept within ±1.25 rad) and only turn while the game is actually reading the mouse (recent poll) and the camera is following.

### 7.3 Give the history camera the previous turn

**If you change the rendered camera, also change the game's previous-frame camera slots to the turn the previous frame was rendered with.** Otherwise TAA, motion vectors and temporal shadow filtering reproject history with a camera that doesn't match what was drawn. Every change of turn (starting, stopping, reversing) then smears objects and shadows. This produced "real bad ghosting of objects and shadows" in JC3 until fixed: keep last handover's T and apply it to the prev world/view slots (0x14/0x394) instead of the current T.

## 8. Other lessons (artifacts and their causes)

- **Display-rate warp:** with an FPS cap below the refresh rate (e.g. 60 fps on 240 Hz), re-warp the last frame to the newest mouse position and present extra frames in between. This makes turning far smoother. Call the real Present for these.
- **Hold on stop:** when the hand stops, the remaining warp should decay smoothly to zero as the game camera catches up, not snap. Snapping showed as jitter on stops.
- **Pitch:** clamp near straight up and down. The view basis flips there and the warp can tear.
- **Black flashes** came from presenting before the warp output was valid, or after a resize before resources were recreated. Check sizes every frame and recreate everything (including the NGX feature) on change.
- **Limits:** cap the warp angle (a "strength" or forward limit). A huge warp after a hitch looks worse than a late frame.
- **UI:** detect the first UI draw and composite the UI back after warping. If the game draws UI in 3D or uses the scene depth for UI, check that the hudless capture point really is before all UI.

## 9. Tooling that made this tractable

- **Telemetry recording** (F10): per-frame CSV with game camera yaw/pitch, counts polled/given/pending, the batch remainder, warp yaw/pitch, draw-ahead turn, handover→present time. Plus frame dumps (hudless, warped, final, mask, stencil, raw depth, cameras as text) and a short sequence of low-res frames.
- **Scripted autotest** (Shift+F10): the mod injects a fixed mouse pattern (steady turn, hard stop, reversal, sine, ramp, diagonal) into the game's input, so every build is measured on identical motion.
- **Offline replay** (`tools/replay.cpp`): runs dumped frames through the real NVIDIA runtime and the mod's own passes, to iterate on artifacts without the game.
- **Simulator** (`tools/lasim.py`): replays telemetry through prediction models. Fit a model to recordings (least squares on what the warp actually needed) before changing the game code. That's how the overshooting speed term was found.
- **Disassembly** (`tools/jcdis.py`): capstone + pefile, function bounds from `.pdata`.
- Measure first, every time. Several "fixes" made something else worse until the cause was measured on a recording.

## 10. Checklist for a new game

1. Confirm the renderer (D3D11 vs D3D12; D3D12 goes through NGX D3D12 or Streamline, see reflex2-framewarp-reshade) and get NGX Frame Warp evaluating on a static frame with a fixed test rotation.
2. Find hudless colour + depth capture points; verify with dumps.
3. Find the camera (view/projection, handedness, reversed-Z, jitter).
4. Find mouse input, its poll rate, sensitivity and the game's camera smoothing; record telemetry.
5. Warp to the modelled hand position; add Reflex sleep and markers.
6. First vs third person: pivot, character mask, hole fill from history.
7. Find the CPU camera handover and the previous-frame camera slots; implement draw-ahead turning only the render copy, with history slots getting the previous turn.
8. Iterate with recordings and an autotest; keep the mean warp under ~1°.
