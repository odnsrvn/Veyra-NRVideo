# Veyra 3D fork

Live 2D to stereo 3D for Apple Vision Pro, streamed by a Sunshine fork to Moonlight XrOS.

```
capture card -> Veyra (NR, frame generation) -> StereoCapture -> shared GPU textures -> Sunshine (capture = veyra) -> NVENC -> Moonlight XrOS
```

## How it works

`StereoCapture` is a `PresentCapture` consumer, so it sees every finished frame (after NR and
frame generation) without changing any upstream pass. The presenter's command list only copies
the frame into one of three slots. Everything else runs on the stereo stage's own queue and
worker thread:

1. `StereoPrep`: frame to depth-model input (NCHW, normalised) plus small luma and colour images.
2. Depth Anything 3 Mono Large (Apache-2.0), fp16 at its native 504x280, on ONNX Runtime + DirectML,
   bound to the same queue. `tools/stereo/export_da3mono.py` builds it from the official weights
   (fixed input size; inverse depth out, the same interface Depth Anything V2 had).
3. `StereoStats`: 2nd/50th/98th percentiles of the model's inverse depth, eased over time, reset at scene cuts.
4. `StereoDepth`: normalise, blend with the previous map where the picture is still (no shimmer),
   follow it where it moves, and never at depth edges (no outline trailing a moving character).
5. `StereoUpsample`: depth to eye resolution by joint bilateral upsampling guided by the picture,
   so depth edges follow the real outlines (hair, faces) instead of the model's coarse grid.
6. `StereoSplat`: forward warp with a depth test (DIBR): every pixel goes to where it lands in each
   eye and the nearest wins (`InterlockedMax` into a z-buffer), so characters cover the background
   cleanly. On steep depth edges pixels snap to the near or far side (no flying pixels), and the
   background's first pixels beside the edge, which carry the character's soft edge colour, are
   left out (no faint outline). Flat regions (HUD) stay on the screen plane and on top.
7. Background memory: the stage's own NVIDIA optical flow between the frames it processes
   (`StereoFlowInput`, half eye resolution), how the background moved (`StereoMotion`: behind a
   character the flow measures the character, so there the nearest background flow is used), and a
   memory of background colour and depth that moves with it and keeps what is hidden behind nearer
   things for up to 1.5 s (`StereoMemory`). Without NVIDIA optical flow it is off.
8. `StereoResolve`: colour for each eye pixel; uncovered gaps (background the character hid) are
   filled from the background memory where it saw that background and it still matches the
   background beside the gap now (fades, flashes and lighting changes make it stale), otherwise by
   mirroring the background beside them, never the character. Full side-by-side output.

Output: `VeyraStereoFrame0..2` (R8G8B8A8, 2 x eye width by eye height) and `VeyraStereoFence`,
whose value n is the last finished frame, stored in texture `n % 3`. Sunshine's `veyra` backend
opens them by name, creates a virtual display of the same size on the same GPU, and copies the
newest frame. Veyra starts Sunshine as a child in a kill-on-close job.

The 3D stage takes at most `fps` frames per second (default 30), always the newest one, so the
rest of the GPU stays with DLSS 5 neural rendering (NR), which runs before it.

## Running

- Beside `veyra_qml_ui.exe`: `onnxruntime.dll`, `onnxruntime_providers_shared.dll` (1.24.4),
  `DirectML.dll` (1.15.4), `models\depth_anything_v3_mono_large_fp16_504x280.onnx`, `sunshine\`
  (the fork's build), and `runtime\` from the official Veyra release (for the DLSS 5 runtime,
  `runtime\experimental\nr-original\nvngx_dlssnr.dll`).
- One click: start `veyra_qml_ui.exe --veyra3d` (a desktop shortcut). It turns the 3D output on,
  keeps one NR layer on "RTX 50 · NVIDIA original" at 1440p (the eye size; native 4K left 21 fps
  with the 3D stage) with NVIDIA optical flow, processes only the game's new frames (60->30, repeats
  skipped), and connects the
  Elgato capture card only (never a webcam; it waits until the card is connected) in native 4K60 (Veyra's "4K supersample" plan, else its
  low-latency plan); the 3D stage shrinks it to the eye size. Set the PS5 to output 2160p. A 2 s tick retries each
  step, so the card can be plugged in later and a dropped capture reconnects.
- Flat 4K instead of 3D, `--veyra2d=N` (N = 30, 60, 90 or 120): the 3D stage passes the finished
  picture straight through at 3840x2160 (`StereoFlat`, 0.15 ms), so Sunshine streams flat 4K.
  N = 30 runs DLSS 5 at native 4K; above 30, DLSS frame generation makes N/30 x frames from the
  game's 30 (2x, 3x, 4x) and DLSS 5 runs at 1440p upscaled to 4K (native 4K plus frame generation
  held only 26-27 real frames a second). Set Moonlight to 3840x2160 at N.
- On a TV instead, `--veyratv=N`: the same picture settings, no Sunshine. Veyra switches the
  physically largest screen to 3840x2160 at its highest refresh up to 120 Hz (a temporary mode,
  restored on exit) and opens fullscreen there once the capture runs. Connect the TV to the
  XG Mobile's HDMI port (not USB-C, which the AMD iGPU drives at HDMI 2.0 without VRR), so the
  picture stays on the RTX 5090 with VRR.
- DLSS 5's optical flow runs at the Balanced preset, grid 4, in every mode (6.6 ms). In the
  4K30 modes (DLSS 5 at native 4K) the Quality preset took 11-15 ms and averaged 29.65 fps in
  10 minutes of play (30 fps only 67% of seconds); Balanced holds 30. Finer grids do not fit a
  game frame (grid 2: 37 ms, 18 fps; grid 1: 76 ms, 11 fps). Native 4K DLSS 5 plus frame generation on the TV overran the frame
  (flow 13.7 + NR 19.7 ms) and frame generation stopped, so frame generation stays at 1440p.
- Desktop shortcuts (folder "GTA VI"): GTA VI 3D (`--veyra3d`), GTA VI 4K30 (`--veyra2d=30`),
  GTA VI TV 4K30 (`--veyratv=30`).
- Every mode sets DLSS 5 size, frame generation and 60->30 itself, since Veyra keeps settings
  between launches (3D turns frame generation off).
- Without the switch, `VEYRA_STEREO=1` turns on only the 3D output (`VEYRA_STEREO_2D=N` for flat).
- Settings: `stereo.ini` beside the executable or in `%LOCALAPPDATA%\Veyra`:

```ini
strength = 0.015       ; total disparity, fraction of eye width
convergence = 0        ; + brings the scene forward
eye_width = 2560
eye_height = 1440
depth_width = 504      ; must match the model's fixed input
depth_height = 280
fps = 30               ; 3D output rate (0 = every frame)
swap_eyes = 0
flat = 0.01,0.76,0.17,0.22   ; up to four x,y,w,h regions kept flat (minimap etc.)
```

## Notes

- The shared textures are render-target only, not UAV: D3D11 cannot open UAV-capable shared
  textures on AMD (E_INVALIDARG). The last pass writes a private texture that is copied in (~0.1 ms).
- Windows may put a new monitor in Duplicate mode (or leave it off) if that is what it remembers
  for that set of displays. Sunshine then switches Windows to Extend once (`SDC_TOPOLOGY_EXTEND`), which Windows remembers.
- A 30 fps game captured at 60 fps: Veyra's automatic duplicate removal (on by default) passes
  only the 30 new frames, so NR and the 3D stage each run 30 times a second.
- White "DLSSNR ... ON" text in the picture is NVIDIA's DLSS indicator, a driver setting:
  `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` `ShowDlssIndicator` = 0 turns it off
  (read when NR starts).
- `veyra_stereo_testpattern` publishes a known SBS pattern through the same names, to check
  Sunshine, the virtual display and the headset without Veyra. NEAR must float in front.

## Status (2026-12-12)

| Check | Result |
| --- | --- |
| Veyra builds with the stage (x64-release, Qt UI) | yes |
| Sunshine fork builds, `capture = veyra` finds Veyra's GPU and frames | yes |
| Sunshine encoders on the 8060S iGPU | AMF H.264 / HEVC / AV1 |
| End to end on the 8060S, 1080p60 file to 5120x1440 SBS | 25 ms GPU per frame (~40 fps) |
| Depth direction | matches the model (verified by measured disparity) |
| Virtual display (SudoVDA 1.10.9 from Apollo 0.4.6) | 5120x1440@60, extended right of the other screens, reused across encoder probes and restarts; removed by the driver's watchdog ~25 s after a crash |
| RTX 5090 Laptop (XG Mobile, PCIe 4.0 x4), Depth Anything V2 Small, 3D only | 8 ms GPU per frame |
| Depth Anything 3 Mono Large 504x280 on DirectML, model alone | 20 ms (TensorRT: 17.5 ms, not worth ~1.5 GB of runtime) |
| Elgato 4K X (2560x1440@60 capture) + DLSS 5 NR + 3D, `--veyra3d` | capture 60 fps, NR 10 ms p95, 3D 28-30 fps into Sunshine |
| Elgato 4K X at native 3840x2160@60 NV12, GTA VI (30 fps), NR + 3D | 30 fps end to end, 3D 19 ms, capture to present 6 ms p95 |
| RTX 5090 Laptop (XG Mobile), GTA VI, `--veyra2d=30` (DLSS 5 native 4K) | 30 fps, GPU 25.9 ms, capture to Sunshine ~30 ms p95 |
| same, `--veyra2d=60/90/120` (DLSS 5 1440p, DLSS FG 2x/3x/4x) | 60/90/120 fps steady, GPU 17 ms, capture to Sunshine ~40/45/47 ms p95 |
| same, `--veyratv=120` (laptop panel, no TV attached) | 120 fps displayed, present to scanout 5 ms |
| same, LG TV 4K120 VRR on the 5090's HDMI, `--veyratv=90/120` (DLSS 5 1440p) | 90/120 fps, GPU 46/50 %, 93/101 W, capture to present 46/49 ms p95 |
| same, `--veyratv=30` (DLSS 5 native 4K, Quality flow; replaced by Balanced) | 29-30 fps, GPU 32.6 ms p95 (flow 13.3, DLSS 5 19.5) |
| Vision Pro / Moonlight | not yet |

## Upstream files touched (keep this list complete)

New code lives in `src/stereo/`, `include/veyra/stereo/`, `shaders/Stereo*.hlsl` and this file.
Upstream files changed only to register it:

| File | Change |
| --- | --- |
| `CMakeLists.txt` | stereo sources, ORT/DirectML include dirs, ten `veyra_shader_stereo_*` targets (after `veyra_shader_virtual_camera_nv12`) |
| `include/veyra/engine/EngineController.h` | include `StereoCapture.h`; `stereo_` member; `outputCaptures_` now fans out to `cameraAndText_` and `stereo_` |
| `src/engine/EngineController.cpp` | constructor: start `stereo_` when `VEYRA_STEREO` is set |
| `apps/veyra-qml/main.cpp` | `--veyra3d`, `--veyra2d=N`, `--veyratv=N` switches and `startVeyra3D()` (sets `VEYRA_STEREO`(`_2D`), NR layer and size, frame generation, 60->30, capture card, TV fullscreen) |

Sunshine fork (`veyra-capture` branch): new `src/platform/windows/display_veyra.cpp`,
`virtual_display.{h,cpp}`, `third-party/sudovda/*`; one-line edits in `display_base.cpp`
(factory), `display_vram.cpp` (include at end), `cmake/compile_definitions/windows.cmake`.
