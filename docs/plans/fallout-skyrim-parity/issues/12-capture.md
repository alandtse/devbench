# 12: `capture`, a screenshot of the frame the player sees

Status: needs-info
Type: task

## Why

An agent or a test that can see the final frame can check what no state read shows: a scope's image, a hand pose,
a menu's layout. `rendertarget dump` gives one engine buffer (G-buffer, a light target), not the composed frame
with UI.

## Contract (Skyrim's, the part to keep)

`capture` (default action) → `{ path, checkpointId, ... }` with `checkpointId` naming the file; `kind`:
`auto` (a registered provider, else 404 unless `allowNative`), `native` (the vanilla screenshot path), `providers`
/ `extensions`. `golden` + `regions` add an SSIM verdict; `burst` / `status` take a frame-locked PNG sequence
through a provider. Skyrim: `src/platform/skyrim/Capture.cpp` (1113 lines). **Port the single-frame capture only**:
`burst` and SSIM goldens depend on a provider mod (Open Shaders on Skyrim) that Fallout does not have, and the
Python client can compare images itself.

## Fallout options

1. **Swap chain backbuffer (flat)**: `BSGraphics::RendererData` has `swapChain` (`IDXGISwapChain*`,
   `RE/Bethesda/BSGraphics.h` line 262) and `swapChainRenderTarget`. Copy the backbuffer to a staging texture and
   write a PNG/BMP, reusing the readback path `rendertarget` built (`core/gfx/`, copy in one frame, map in a later
   one, main thread only). Timing: the backbuffer holds the finished frame only between the last draw (UI
   included) and `Present`; reading it at devbench's drain point may give the previous or a cleared buffer. A
   `Present` hook (the swap chain's vtable) is the reliable point. `Device_Fallout4.cpp` already resolves the
   renderer data by ID on every runtime.
2. **VR**: the game submits each eye to the OpenVR compositor; the desktop window is a mirror. Options: the
   left-eye texture the game submits (hook `IVRCompositor::Submit`, which devbench's VR input code already wraps
   at the OpenVR boundary, `core/VRInput.cpp`), or the mirror window's backbuffer (what the user sees on the
   monitor, often cropped and distorted).
3. **Native fallback**: the game's own screenshot key (`bAllowScreenShot` in the INI, PrintScreen) writes to the
   game folder. Is there a callable function (Skyrim's `MenuControls::QueueScreenshot`)? Not mapped in
   FO4-CommonLib; would need RE. Lowest value.

## Open questions (why needs-info)

- Which option per runtime: recommended 1 on flat (with a `Present` hook) and the submitted eye texture on VR.
- Image format: BMP (as `rendertarget dump`, no dependency) or PNG (smaller; needs an encoder: stb_image_write is
  one header). Skyrim writes PNG.
- Where files go: `Data/F4SE/Plugins/devbench/captures` as `rendertarget dump`, with the MO2 caveat Skyrim's
  `usvfsLoaded` / `resolveRealPath` handle (under MO2 the write may land in `overwrite`).

## Done when

- A flat AE capture shows the HUD and the world as on screen; a VR capture shows the left eye with the HUD.
- The file path in the reply opens; under MO2 the reply says where it really landed.
- Schema, fallback, FALLOUT4.md updated, including the timing point chosen and why.
