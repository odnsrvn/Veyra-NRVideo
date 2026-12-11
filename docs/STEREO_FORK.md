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

1. `StereoPrep`: frame to Depth Anything V2 input (NCHW, normalised) plus a small luma image.
2. Depth Anything V2 Small (Apache-2.0), fp16, on ONNX Runtime + DirectML, bound to the same queue.
3. `StereoStats`: 2nd/50th/98th percentiles of the model's inverse depth, eased over time, reset at scene cuts.
4. `StereoDepth`: normalise, dilate near values by one texel (no halos), blend with the previous
   map where the picture is still (no shimmer), follow it where it moves (no ghosting).
5. `StereoWarp`: both eyes by fixed-point backward warp, full side-by-side, flat regions (HUD) on
   the screen plane, written straight into the shared output.

Output: `VeyraStereoFrame0..2` (R8G8B8A8, 2 x eye width by eye height) and `VeyraStereoFence`,
whose value n is the last finished frame, stored in texture `n % 3`. Sunshine's `veyra` backend
opens them by name, creates a virtual display of the same size on the same GPU, and copies the
newest frame. Veyra starts Sunshine as a child in a kill-on-close job.

## Running

- Beside `veyra_qml_ui.exe`: `onnxruntime.dll`, `onnxruntime_providers_shared.dll` (1.24.4),
  `DirectML.dll` (1.15.4), `models\depth_anything_v2_small_fp16.onnx`, and `sunshine\` (the fork's build).
- Set `VEYRA_STEREO=1` before starting Veyra (a UI switch is planned).
- Settings: `stereo.ini` beside the executable or in `%LOCALAPPDATA%\Veyra`:

```ini
strength = 0.02        ; total disparity, fraction of eye width
convergence = 0        ; + brings the scene forward
eye_width = 2560
eye_height = 1440
depth_width = 700      ; model input, multiples of 14
depth_height = 392
swap_eyes = 0
flat = 0.01,0.76,0.17,0.22   ; up to four x,y,w,h regions kept flat (minimap etc.)
```

## Notes

- The shared textures are render-target only, not UAV: D3D11 cannot open UAV-capable shared
  textures on AMD (E_INVALIDARG). The warp writes a private texture that is copied in (~0.1 ms).
- Windows may put a new monitor in Duplicate mode (or leave it off) if that is what it remembers
  for that set of displays. Sunshine then switches Windows to Extend once (`SDC_TOPOLOGY_EXTEND`), which Windows remembers.
- `veyra_stereo_testpattern` publishes a known SBS pattern through the same names, to check
  Sunshine, the virtual display and the headset without Veyra. NEAR must float in front.

## Status (2026-12-11)

| Check | Result |
| --- | --- |
| Veyra builds with the stage (x64-release, Qt UI) | yes |
| Sunshine fork builds, `capture = veyra` finds Veyra's GPU and frames | yes |
| Sunshine encoders on the 8060S iGPU | AMF H.264 / HEVC / AV1 |
| End to end on the 8060S, 1080p60 file to 5120x1440 SBS | 25 ms GPU per frame (~40 fps) |
| Depth direction | matches the model (verified by measured disparity) |
| Virtual display (SudoVDA 1.10.9 from Apollo 0.4.6) | 5120x1440@60, extended right of the other screens, reused across encoder probes and restarts; removed by the driver's watchdog ~25 s after a crash |
| RTX 5090 (NVENC, DLSS, 60 fps), capture card, Vision Pro | not yet: needs the hardware |

## Upstream files touched (keep this list complete)

New code lives in `src/stereo/`, `include/veyra/stereo/`, `shaders/Stereo*.hlsl` and this file.
Upstream files changed only to register it:

| File | Change |
| --- | --- |
| `CMakeLists.txt` | stereo sources, ORT/DirectML include dirs, four `veyra_shader_stereo_*` targets (after `veyra_shader_virtual_camera_nv12`) |
| `include/veyra/engine/EngineController.h` | include `StereoCapture.h`; `stereo_` member; `outputCaptures_` now fans out to `cameraAndText_` and `stereo_` |
| `src/engine/EngineController.cpp` | constructor: start `stereo_` when `VEYRA_STEREO` is set |

Sunshine fork (`veyra-capture` branch): new `src/platform/windows/display_veyra.cpp`,
`virtual_display.{h,cpp}`, `third-party/sudovda/*`; one-line edits in `display_base.cpp`
(factory), `display_vram.cpp` (include at end), `cmake/compile_definitions/windows.cmake`.
