# Experimental native-motion frame generation, 2026-12-15

Isolated branch based on 6a6c7874b. No changes to the playable release, kernel,
launcher defaults, Neon worktree or its GPU benchmarks.

## Implemented
- Opt in at process launch with KYTY_FRAMEGEN_BACKEND=native-motion. The existing
  live FG on/off switch, fixed 2x pacing and working-height configuration are unchanged.
- Only strict paired HUD-less SDR paths with RGBA8 or A2B10G10R10 are eligible.
  HDR, dynamic FG, unsupported formats and missing resources retain FSR3 or show
  the real frame. This is not a request to enable dynamic FG.
- Independent single-pass Vulkan compute shader: current-to-previous native
  motion in guide pixels, midpoint backward gather with one refinement, depth
  discontinuity / colour disagreement rejection, current-frame HUD protection,
  linear-light blend for SDR. Uses existing corrected motion, depth and two
  alternating HUD-less surfaces. No code from upstream GPL-3 projects is copied.
- Uses push descriptors; submitted image views retire against the presenter timeline.
  Skips FSR3 prepare, optical flow, interpolation, and the flow-color blit on the
  eligible path. Keeps existing guide copies, MV check, working-color preparation,
  FSR3 contexts and allocations for fallback. This is not yet a zero-copy backend.
- On reset or missing history, show only the real frame; on native dispatch
  failure, restore FSR3 on the next frame with fresh history. Diagnostic dump
  metadata tracks the native frame, but debug overlays are not implemented.
- Existing FG timing slots cover copies, MV check, native dispatch, total.

## Upstream evidence
- Swordpdf/ps5-framegen HEAD 64362101757cdd6f7df9eeb984cb53f03f1fbfca:
  standalone Vulkan optical-flow interpolator; GPL-3 repository.
- Swordpdf/ps5-mvfg HEAD 13e23e119eef00b4016abd2c0dcf2557c5007d61:
  game motion/depth generator and real-frame HUD masks; GPL-3 repository.
  Both inform the architecture; this candidate is not a port of their source.
- BlackBearRevived/ps5-helixsr HEAD b9866ecae8452e51cae3860f3f6471b14882f6d9:
  actual native Model E Vulkan runtime, cloned into the separate research directory.
  The old blackbearreloaded URL fails. Runtime header is GPL-3.0-or-later; root
  license GPL-3. Runtime records into the application's command buffer, uses
  linear RGBA16F colour, R32F depth, RG16F motion, fixed render/output dimensions,
  one in-flight dispatch per context, and user-provided NVIDIA model assets.
  Project reports 2.1 ms 1080p, 3.0 ms 1440p, 5.6 ms 4K on PS5; not BC250 results.
  No reactive mask or SDR input in that SDK. Need compatible licensing/provenance
  before linking it into GPL-2-only Kyty, and check RADV device features,
  correct resource conventions, and context caching for live render resize.
  No NVIDIA binaries, kernels or model files were imported.
- BlackBearRevived/ps5-fsr4 HEAD f1c441a967a41fc034c32434d86c31deba8fdfef
  exists; not yet audited or integrated.

## Validation and next gates
GLSL built with glslangValidator -V --target-env vulkan1.2 -Os, SPIR-V validated.
C++ frameGen.cpp compiled independently at -O3 against existing dependency include
paths with candidate source headers; no full link, game launch or GPU measurements.
Must test 1440p and 4K on both TAA and PSSR routes: history resets, native masks,
disocclusion, camera cuts, HDR fallback, live resolution/FG switching, image view
retirement and pacing. The shader uses current depth only; previous-depth
occlusion, global scene-cut detection and character-specific protection remain
unvalidated. Conservative per-pixel fallback can reduce interpolation quality.
Measure actual game timing before making it selectable in the control centre.
