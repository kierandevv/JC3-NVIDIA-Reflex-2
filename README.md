# NVIDIA Reflex 2 Frame Warp for Just Cause 3

A ReShade add-on that brings NVIDIA Reflex 2 (Frame Warp, plus Reflex Low Latency) to Just Cause 3. It uses NVIDIA's real Frame Warp runtime (`nvngx_latewarp.dll`, the one THE FINALS ships). Just before each frame is shown, the runtime turns it to where the mouse points at that moment, so turning the camera feels as if the game ran with much less delay.

Built on [reflex2-warp-lab](https://github.com/chasmlol/reflex2-warp-lab), with the draw-ahead approach taken from [reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade).

> **Single-player only.** The add-on hooks the game's rendering and mouse input, and changes the renderer's copy of the camera in memory. Use at your own risk. Not affiliated with NVIDIA, Avalanche Studios, Square Enix or ReShade.

**No NVIDIA files are in this repository.** You get `nvngx_latewarp.dll` from THE FINALS in your own Steam library (see reflex2-warp-lab's instructions).

## What it does

- **Frame Warp.** The finished game frame, without its HUD, is warped by NVIDIA's runtime to the newest mouse position, then the HUD is put back on top.
- **Draw-ahead.** Once per frame the game hands its camera to the renderer as a render-only copy (`JustCause3.exe+0xC47D8`). The add-on turns that copy around Rico to where the mouse is expected to be when the frame is shown. The game's own camera and aim are never touched. The warp then only has to fix the small prediction error, so much less scenery is uncovered around Rico and at the screen edges.
- **Third-person handling.** Rico is masked out of the warp using the game's stencil tags. Uncovered scenery is filled from the previous rendered frame (depth-checked), and the warp orbits the camera around Rico as the game does.
- **Display-rate warp.** With an FPS cap below your refresh rate, the last frame is warped again to the newest mouse position between game frames.
- **Reflex Low Latency** through NVAPI, and an FPS / latency counter.

## Install

1. Install [ReShade](https://reshade.me) 6.8 or newer, **the build with full add-on support**, for `JustCause3.exe` with the DirectX 10/11/12 option (it becomes `dxgi.dll` in the game folder).
2. Copy `JC3Reflex2.addon64` (from `build\`) and `nvngx_latewarp.dll` into the game folder, next to `JustCause3.exe`.
3. Start the game. Settings are kept in `JC3Reflex2.ini`, and a log is written to `JC3Reflex2.log`.

The older ASI build (`JC3Reflex2.asi`, for Ultimate ASI Loader) is still built, but it must not be installed together with the ReShade add-on.

## Keys

| Key | Action |
|---|---|
| F8 | Frame Warp on/off |
| F7 | Counter on/off |
| F5 | Counter details |
| F6 | Reflex mode |
| F9 | FPS cap: off / 30 / 60 / 120 / 240 |
| F11 | Warp strength |
| F3 | Draw-ahead (look-ahead) on/off |
| F4 | Hole in-paint on/off |
| F10 | Record 15 s of telemetry, three frame dumps and a frame sequence |
| Shift+F10 | **Autotest**: a scripted 10.5 s mouse pattern (turns, hard stops, reversals). Hands off the mouse while it runs. Recorded like F10, and identical every time, so builds can be compared |

## Building

Requires Visual Studio 2022 or newer (or the Build Tools) with C++, plus Git with Git LFS.

```
build.bat
```

This fetches MinHook, Dear ImGui 1.90.4, NVAPI, ReShade 6.8's add-on headers and the NGX SDK into `deps\`, then builds `build\JC3Reflex2.addon64` and `build\JC3Reflex2.asi`.

## Files

- `src/jc3reflex2.cpp`: the mod (warp, draw-ahead, mask, in-paint, Reflex, overlay, telemetry).
- `src/addon.cpp`: the ReShade add-on entry (device, swap chain and present events).
- `src/discovery.inl`: read-only investigation tools. These include the constant-buffer camera survey (`JC3Reflex2_cbsurvey.txt`), the camera write trace (`JC3Reflex2_trace.txt`), the view-setup probe (`JC3Reflex2_viewprobe.txt`) and the draw-ahead hook test (`JC3Reflex2_datest.txt`). Each starts when its file is placed next to the game.
- `tools/replay.cpp`: offline replay of frame dumps through NVIDIA's runtime and the in-paint passes.
- `tools/lasim.py`: look-ahead simulator over recorded telemetry.
- `tools/jcdis.py`: disassembles JustCause3.exe functions using the binary's unwind table.
- `tools/check_shaders.py`: compiles the mod's HLSL with fxc.
- `docs/FINDINGS.md`: what was learned, written to carry the approach to another game.

## Licence

MIT for the files in this repository. Third-party code is fetched at build time under its own licences.
