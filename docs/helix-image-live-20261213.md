# GTA VI Helix image quality and live render size (2026-12-13)

Branch `integration/helix-image-live-20261213`, on `a121f87d` (integration/etisare-mastag-present-20261213: public
v0.1.8 core `59c6b10e` plus the opt-in VRR anchor, direct detile and trace fixes). Upstream read: Etisare `27334cf7`,
`9c1c21d9`, `d7f36513`, dev `fff8cbac` (audit-current/etisare).

**Nothing here was run in the game.** Everything below comes from three sources: reading the code, unit and selector
tests, and the packaged launcher's dry run (`--check`), which exits before the emulator starts. This report does not
claim the haze is fixed. That needs the staged A/B with the player present (last section). **Correction
(2026-12-13, docs/helix-pssr-inputs-20261213.md):** the active symlink names the v0.1.6 file, but that file is
v0.1.8 (both AppImages hash to `da0dfd5d…`), so the earlier haze reports did come from v0.1.8. The inference from
the file name was wrong. The staged control arm is the public v0.1.8 core.

## Summary

| Item | Result | Default |
|---|---|---|
| GTA VI exposure image [2,272] | Kept out of HLX. The composite route gives HLX the display-referred scene after the title's own exposure and tone mapping, so passing it on would apply exposure twice. DLSS uses exposure only in HDR mode, and Preset E doesn't take it. Now probed read-only. | not fed (unchanged) |
| Render generation guard | The reused TAA descriptors, the composite's cached table/constants and the jitter predictor are never served across an explicit resize | **on** (acts only at a resize) |
| In-place live resize under Helix | Keeps the helper when the new size fits its layout. History is reset, and the first new-size frame gets the 15 s reply window. Falls back to the existing restart path | opt-in `KYTY_GTA_LIVE_INPLACE=1` |
| Image probe | Per size: route counts (HLX / unresolved / title-TAA waits), forwarded jitter range verdict, exposure image values | opt-in `KYTY_GTA_IMAGE_PROBE=1` |
| FSR 4 colour transfer | Sets the layout flag for perceptual colour (FFX `NON_LINEAR_COLORSPACE`) on the display-referred route | opt-in `KYTY_HLX_COLOR_TRANSFER=srgb` |
| Selector | Forwards the three switches when set. Keeps an explicit `KYTY_GTA_TAA_MASK=0` | unset stays unset |
| A/B harness | 44 staged isolated arms (control = public v0.1.8 core), log analyser, crop metrics | — |
| Wire protocol | Unchanged (no exposure region). No old/new helper mismatch is possible | — |

Commits: `077074c9` guard logic + tests, `f8e7f6fe` core integration, `58ebf7e3` selector forwarding,
`ed3ba3ed` selector mask override, `34669e74` harness, plus this report.

## 1. What GTA VI actually feeds Helix (PPSA38500 01.002.001, SELF `f32c890c6adf`)

The native profile is the **base PS5 TAA + final composite**, not a PSSR dispatch. The PSML mfsr2 route is
`static_layout_verified` and `emulator_support: not_implemented`. It only runs in PS5 Pro mode, which GTA VI does not
use here (see §3). The composite route (`CompositeRouteWanted`: startup preset, HLX mode) runs as follows:

1. **TAA `be611ec637b50b49`** (CS, render size). The capture reads colour [2,208], depth [2,112], motion [2,304] and
   output [2,624], plus the history mask [2,336] when `KYTY_GTA_TAA_MASK=1`. The title's TAA is skipped and replaced
   by `copy4_scale`, which writes the jittered colour × scale into the TAA output. Depth and motion are copied into
   HLX's regions **at this point** (early guides), because by the final composite GTA has reused that memory.
2. The title's post chain then runs at render size on that **unresolved, jittered** image and writes a 2_10_10_10
   UNORM scene (format 50, display-referred).
3. **Final composite `ff9ad6962ce37a33`**. The scene is copied into HLX colour, through `despeckle4` by default.
   HLX reconstructs 4K. The title's composite draw then samples HLX's output with a patched copy of its table
   (source size = 3840x2160) and blends the UI on afterwards.

Same-frame identity: the composite takes only the TAA invocation it armed (`g_composite_armed == id`). It uses the
early guide copies only when they came from that same invocation (`g_early_guides == taa_id`). With
`KYTY_HLX_EARLY_GUIDES=0`, which is not the default, it would read reused guest memory.

### Exposure

- The TAA reads a 1x1 RGBA32F image at [2,272] (11-26 captures). The shipped calibration says `exposure: null`,
  meaning the TAA's output/input luminance ratio was within 4 % of 1 in ≥ 90 % of the calibration frames
  (`FindExposure`). So the TAA does not scale its output by exposure, and `copy4_scale`'s factor of 1.0 is right.
- HLX sees the scene **after** post-processing and tone mapping. The layout flags clear HDR (0x1) and auto-exposure
  (0x20), and pre-exposure is 1.0.
- NVIDIA DLSS guide (31 Mar 2026), §3.9: exposure is needed "when processing in HDR". It is "only supported by
  Presets J and K", so Preset E has none. §3.1: LDR mode expects encoded, non-linear colour.
- FFX 2.4 `ffx_upscale.h`: exposure is an optional 1x1 resource or auto exposure.
- Verdict: feeding [2,272] on this route would be wrong (applied twice, or ignored by Preset E). It would only make
  sense for a route that reconstructs linear HDR before post, and no such GTA route exists.
  `ExplicitExposureEnabled()` stays `false`. What the channels mean is **not** established. The probe records the
  descriptor (format, size, tiling, metadata) and the texel's four floats per window, so one run shows whether
  channel 0 follows eye adaptation.

### End-to-end parameter table (GTA composite route)

"Verified" means checked against runtime data: an earlier capture or a log line. "Code" means read from the source
only, not observed in a run.

| Parameter | GTA source | Captured | HLX FSR 4 VK | HLX FSR 4 D3D12 | HLX DLSS (NGX VK / D3D12) | Status |
|---|---|---|---|---|---|---|
| Colour | final composite scene T# (fmt 50, display-referred) | per composite, despeckled by default | `color` | `color` | `Color` | verified (11-27 captures); despeckle effect on detail: **not measured** |
| Depth | [2,112] Z32F read as R32F | early copy at TAA | `depth` | `depth` | `Depth` | verified format; same-frame: code |
| Motion | [2,304] RG16F, pixels, sx=sy=1 | early copy at TAA | `motionVectors`, scale (1,1) | same | `MotionVectors`, `MV_Scale` (1,1), `MVLowRes` | calibrated at 1080p; other sizes: **not verified** (units are pixels per calibration) |
| Jitter | table [2,656,0] dw 24/25, NDC-like, image-measured −960/540 @1920x1080, × render/1920 | per TAA; ring predicts unread frames | `jitterOffset` | same | `Jitter_Offset_X/Y` | 1080p calibrated; 720/1296/1440: **not verified** → probe verdict |
| Reactive / bias mask | [2,336] R8, `KYTY_GTA_TAA_MASK=1` (launcher default; our tree only) | per TAA, size-checked, never reused | `reactive` | `reactive` | `Bias_Current_Color_Mask` + `FSR.reactive` | **meaning not proven** (history control, not alpha) → A/B arm |
| Transparency / composition | none | 1x1 = none | not set | not set | not set | — |
| Exposure texture | [2,272] 1x1 RGBA32F | probe only | not set | not set | not set (`Exposure_Scale` 1) | correct for LDR route (above) |
| Pre-exposure | — | 1.0 | 1.0 | 1.0 | `Pre_Exposure` 1.0 | code |
| Render size | colour extent | per frame (0x6f8) | `renderSize` | same | create `Width/Height` + subrect dims | verified (menu_resolution logs) |
| Output size | HLX output region | 3840x2160 | `upscaleSize` | same | `OutWidth/Height` | verified; the FIT composite_out fix is equivalent to upstream `d7f36513` |
| Reset | first frame, pause > 0.1 s, upscaler change, level change | `0x718` + `g_hlx_reset` | `reset` | `reset` | `Reset` | code |
| Frame time | composite interval | 0x710 | `frameTimeDelta` | same | `FrameTimeDeltaInMsec` | code |
| Camera near/far/fov | profile (none for GTA) | defaults | FFX defaults (1e30 / 0.1) | same | `FSR.camera*` | code |
| Flags | calibrated `0x79` (HDR, inverted, infinite, auto exposure, dynamic res); the SDR composite route strips HDR and auto exposure → `0x58`; the HDR composite variant keeps `0x79` | layout | create flags | create flags | `DepthInverted`, no `IsHDR`, no `AutoExposure` | code. A HelixSR log excerpt in our tests (BC-250, 12-12, `max render 2560x1440, flags 0x79`) shows a run created with HDR + auto exposure; whether that run was HDR or a misconfigured SDR run is **not known**, so the analyser flags `hdr_flags_on_sdr`. `NON_LINEAR_COLORSPACE` **not set** by default (FFX LDR default is linear) → opt-in A/B |
| Sharpening | off | 0 | off | off | `Sharpness` 0 | code |

## 2. Haze after live steps: candidates and what the log can now prove

Ranked by how directly each candidate explains "haze after a step, Etisare feels better". None is proven yet.

1. **Etisare does not run HLX after a step.** Upstream `27334cf7` + dev `fff8cbac`: `RrResolve` changes `g_level`
   only while no HLX helper runs (`!hlx_on`). The composite route then requires render size == `LevelSize(g_level)`,
   so every step under HLX hands the frame back to the title's TAA plus the title's bicubic stretch. The only trace
   is up to three `composite_route_waits` lines. So "better in Etisare" compares our HLX output at the new size
   against the title's own TAA at that size. Our path does reach HLX after a step: `network_active` requires a
   completed HLX composite at the new size and 4K output.
2. **Despeckle on HLX's colour input** (`KYTY_HLX_DESPECKLE=1`, default in ours and upstream). It clamps every pixel
   of the jittered, unresolved scene to its 8 neighbours' range. That also removes legitimate single-pixel detail
   (thin geometry, distant edges, speculars), which is exactly what jittered samples give a temporal upscaler. The
   share of such detail grows as the render size falls, which matches "softer after a downshift". Upstream applies
   it too, but after a step its HLX is not in use (item 1). A/B arm: `nodespeckle`.
3. **History mask as reactive/bias** (`KYTY_GTA_TAA_MASK=1`). Only our tree has it; upstream has no such code. It
   feeds an R8 image whose meaning is not proven into FSR's `reactive` and DLSS's bias-current-colour. If its 1s
   mean "keep history", that input works against reconstruction. A/B arm: `maskoff`. The selector previously forced
   it to 1; it now keeps an explicit 0.
4. **FSR 4 colour transfer.** The input is perceptual, but FidelityFX is told it is linear LDR. This affects FSR 4
   only; DLSS's LDR mode already expects encoded colour. A/B arm: `srgb`. The shipped helper passes layout flags to
   `ffxCreateContext` unchanged but sets no per-dispatch transfer flag (`FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB`).
   The helper could not be rebuilt here because the NGX SDK headers are absent.
5. **Post on unresolved frames.** DOF, pause/loading blur and bloom run on the jittered image (a design property of
   the composite route). Upstream's `KYTY_UPSCALER_KEEP_TAA_HASHES` (addigaz HelixSR PR #9) keeps the title's TAA
   while 5 listed post shaders run. It is unverified upstream and reported at 30 → 18 fps in focus view. Not ported;
   it is a candidate if haze shows up right after the menu (pause blur).
6. **Title-side transient.** The reset (flag 0xe3bdd40, same in both trees) recreates the render targets, and eye
   adaptation re-converges. It affects both arms. Compare screenshots ≥ 10 s after a step.
7. **Stale state across the resize.** In our restart path the timing already protected it: retire plus native gap
   take ≥ 1 s, and the 0.5 s windows expire. The jitter predictor's exact-float period check rejected mixed-size
   windows. The generation guard now makes this hold by construction, which the in-place path needs.
8. **Jitter scale at 720/1296/1440.** The conversion assumes an NDC-like constant (× render/1920). If it were in
   pixels, 1440p would get 1.33× jitter, which means blur. The probe's verdict (`too_large`/`too_small`) settles it
   per size in one run.
9. **History reset after a step.** Present in both paths: `g_hlx_reset` at the level change, plus the composite's
   `elapsed > 0.1` reset after the gap.

The analyser classifies each step into `fallback_taa`, `unresolved_frames`, `jitter_scale`, `wrong_output`, `hdr_flags_on_sdr`,
`helper_failed`, `no_hlx_at_new_size` or `inplace_fallback`. The A/B arms cover despeckle, mask and colour transfer,
which leaves post effects and the title-side transient.

## 3. PSSR HLE routes (not used by GTA VI here)

| Field | PSML (`libPsml.cpp`, `Psml`) | PSML mfsr2 (`Mfsr2`, GTA's static import) | Host renderer (`renderPssr.cpp` → `upscaler/dlss.cpp`, `fsr.cpp`) |
|---|---|---|---|
| output / color / motion / depth | forwarded | forwarded | resolved as textures; DLSS/FSR only if depth + motion present and no `kSpatialOnly` |
| exposure | descriptor forwarded | descriptor forwarded | DLSS `ExposureTexture`, FSR `exposure` (only if bound) |
| pre_exposure | forwarded, 0 → 1 | forwarded, must be > 0 | DLSS `Pre.Exposure`, FSR `preExposure` |
| previous_depth | **ignored** | — | — |
| particle_mask / particle_bits | — | **ignored** | — |
| motion_offset ≠ 0 | → spatial only | → spatial only | linear-scale fallback |
| motion_gamma ∉ {0,1} | → spatial only | — | — |
| depth_range | — | **ignored** (assumes [0,1]) | — |
| encoding ≠ 0 / dilated motion | — | → spatial only | — |
| VIEW_DEPTH / PASS_THROUGH / VR lookup | → spatial only | — | — |
| reverse depth / auto exposure flags | bits 15/16 | bits 0/1 | DLSS `DepthInverted` / `AutoExposure`; FSR same |
| reset | param | param + first dispatch | forwarded; also on re-creation |
| sharpness (+0x6c) | — | **not read** (struct ends at flags) | — |
| x / y offset | forwarded | forwarded | DLSS subrect base; FSR requires 0 |
| colour space | — | `color_space` (context) not used | DLSS always `IS_HDR` |

The GTA profile's mfsr2 offsets match the `Mfsr2::DispatchParameters` static asserts up to `flags` (0x68). None of
it has run (Pro mode only); the selected route is `taa`. Pro mode is not forced, and no PSSR input is claimed
proven.

## 4. Live resize: our path, upstream, and the in-place option

Our transaction (`LiveSwitchTick`): FG drain → Drain (≥ 60 frames) → retire helper → title resize under its own TAA
→ 30 frames confirmed on the GPU descriptors → `ApplySettings` (new level) → native gap ≥ 1 s → new helper → done
once a 4K HLX composite completes at the new size. The title TAA covers every frame in between, so the jittered
scene is never shown without a composite. It is safe and measured slow (14–15 s; memory note 2026-12-12).

Upstream: `27334cf7` never runs HLX after a step (item 1 above). `9c1c21d9` is a menu staging/keep-revert UI (KYTY_MENU_V2;
434 lines in `gameMenu.cpp`) that applies the upscaler + render request together. `d7f36513` (FIT leaves the composite
output at 4K) is already equivalent here.

`KYTY_GTA_LIVE_INPLACE=1` (new):

- **Decision** (`LiveGuard::DecideInPlace`, tested): same upscaler, helper healthy and serving that backend, FG
  drained, layout has the dynamic-resolution flag, every input region (colour, depth, motion, mask if present) holds
  the new size, output region still 3840x2160. Our layout is sized at the start preset, so steps down from the start
  size and back up to it are in place, and steps above it (1080 start → 1296/1440) use the restart path. Each
  decision is logged (`live_inplace decide`, with the layout).
- **Title side unchanged:** Resize + 30-frame Confirm run under the title's TAA. The tick keeps the TAA, the helper
  gets no frame, and nothing armed is pending.
- **Apply** (`ApplyLevelInPlace`): new preset level, new render generation, `g_hlx_reset`, composite reset timer,
  cached capture / composite / jitter ring dropped, `g_hlx_good` 0. Arms a one-frame 15 s reply window for the new
  size, because HLX DLSS re-creates its NGX feature there (`Ensure`). FSR 4 keeps its context
  (`maxRenderSize` = layout).
- **Verify:** done only when a 4K composite completes at the new size (`inplace_active`). If the helper fails,
  retires or takes > 20 s, the existing retire / native gap / restart path takes over at the new size
  (`inplace_fallback_restart`).
- FG resumes only after a verified step (existing rule).
- Expected effect: the retire/restart and native gap disappear for down steps. The title's own resize pause
  (5–8 s measured earlier) remains. This has not been measured.

The staged keep/revert menu (`9c1c21d9`) is not adapted. It is a UI rework of a menu that differs from ours, and
the brief left it optional. The trainer menu is untouched. A minimal design for later: stage the row, apply
upscaler + render request in one `RequestLiveRender`, keep/revert timer that requests the previous preset (whose
step is in place when it fits).

## 5. Build and tests

Built from `f8e7f6fe` (clean); the core sources are identical at HEAD (later commits: selector, tools, docs).
`~/kyty/build/helix-image-live-20261213/relink.py` (copied unchanged from the previous build) reuses the read-only
fg-latency object cache at `db4bfc97`. It checks that the cache is clean and valid first, recompiles the 51 objects
whose recorded dependencies changed, and checks that no project header leaked from the cache tree. The cache was not
written, and no AppImage was built or installed.

| Output (`final/`) | SHA-256 |
|---|---|
| `kyty_emulator` (`v0.1.8-preview-f8e7f6fe`) | `4b3c0d24da0544af345ebccc78c7f549d4fb4e8180d8df1339f50113b455ba9e` |
| `native_gpu_live_resize_guard_tests` | `3c510779562b53b4496d520512e80c1ac354e765ca16f5870a611a4c437ba330` |
| `video_out_vrr_tests` | `546464808bcf98c08b951ff7db6dd4b5f6b76fe4c05d09195f7251b6577a7381` |
| `native_gpu_flip_trace_tests` | `68d9ae9beeb5dff1e807d18455c332cc7b952e244e7022f621e14e0401603fc0` |
| `gta_render_scale_tests` | `e74babbe05b990b906b8f946aa851e16b59bdc7d1584c0b39137f6462875fb58` |
| `performance_overlay_tests` | `f05f22e42555fd83ff15f35f9101543b0ca57e107cd1841fca22473a9dbc9678` |

| Suite | Result (log in the build dir) |
|---|---|
| `native_gpu_live_resize_guard_tests` (new) | 1160 checks passed; also under ASan/UBSan (`live-resize-guard-asan.log`). Mutation-checked: removing the generation from the ring or from reuse, any capacity check, the flag/output/FG checks, the verdict thresholds or its once-only report each fails it |
| `video_out_vrr_tests`, `native_gpu_flip_trace_tests`, `gta_render_scale_tests`, `performance_overlay_tests` | pass (`final/*.log`) |
| Selector: `test_helix_image_selector` (new; fails against the previous selector), `test_pacing_selector`, `test_winmap_selector`, `test_hlx_skip_guard` | 25 OK (`selector-tests.log`) |
| Harness self-test `test_live_render_ab` | 8 OK (`harness-tests.log`) |
| Staged dry runs (launcher `--check`, no game) | backend SHA, start preset, upscaler, FG and each arm's switches as intended (`staged-dry-runs.log`); `KYTY_GTA_TAA_MASK`/`KYTY_HLX_DESPECKLE` 1/1 by default, 0 only in their arms |
| `nativeUpscaler.cpp` compile | no new warnings (6 pre-existing) |

Not run: any game; the full ctest set; the helper (not rebuildable here).

## 6. Limitations

- No gameplay evidence for any change. Not shown: that in-place steps work on BC-250 (HelixSR's handling of a render
  size below the layout for DLSS (subrect) and FSR 4, and how long the DLSS feature re-creation takes), any frame-time
  effect, or that any arm reduces haze.
- `KYTY_HLX_COLOR_TRANSFER=srgb` with the shipped helper sets only the create flag. Whether HelixSR's FSR 4 honours
  it is unknown. Its `HLX_FSR.log` prints the flags it was created with (SDR route: `0x58` without, `0x158` with the switch), which confirms delivery.
- The exposure probe reads guest memory from the CPU while the GPU may be writing it, so a value can be one frame
  old. A metadata-compressed image is not read. It is diagnostic only.
- Probe "lost" counts are window-based (±1 at a window edge).
- The in-place path covers GTA VI only, within the start layout. Ghost of Yotei and other titles are unchanged.
- No layout capacity above the start size: going from a 1080p start to 1440p keeps the restart path. Pre-sizing the
  layout at 1440p would cost about 20 MiB of helper textures and a larger FSR 4 context. That is not measured, so it
  is not done.
- GTA VI Ultra Quality (1656p) and DLAA are not offered, unchanged.

## 7. Recommended next A/B (with the player present)

Stage: `~/kyty/test-runs/helix-image-live-20261213/` (44 arms; `tools/live-render-ab/README.md`). Run
`python3 -I launch.py ARM` (`--check` = dry run). Same save (restored every run), same spot, camera still, 10 s settle,
screenshot plus a 2 s burst per state, `frames.csv` over the same window. One knob per pair, in A B B A order.

1. **Which build the haze reports came from:** `pub-dlss-fgoff-1080` vs `test-dlss-fgoff-1080` at 1080 (no step).
   They should match except for the probe.
2. **T1, same final size:** 1080 start (`test-<up>-fgoff-1080`) vs 1440 start stepped to Performance
   (`test-<up>-fgoff-1440`), then the same with `inplace-…`. Analyser: HLX share ≈ 1 at 1920x1080 after the step;
   reset seen; jitter `ok` at 1440 and 1080.
3. **T2, 1080 → 720 → 1080:** `test-…`, `inplace-…`, `pub-…`. S1 vs S3 crops must match. Record the step seconds
   (analyser) and the frame times.
4. **Inputs at 1080 and at 720:** `nodespeckle-…`, `maskoff-…` vs `test-…`; `srgb-fsr4-…` vs `test-fsr4-…`.
5. **FG:** repeat 2–3 with `fgon` once the base steps hold.

Decision rule: default nothing until a knob wins in both orders on the crop proxies and by eye, with HLX share ≈ 1,
no `lost` frames and no frame-time regression.
