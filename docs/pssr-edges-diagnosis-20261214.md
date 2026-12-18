# GTA VI Native PSSR Edge Quality Diagnosis and Targeted Fixes (2026-12-14)

Scope: fixed `1920x1080 -> 3840x2160` (`performance`, 32-phase jitter, FG OFF, `pssr_edge.s` AA shader OFF), `integration/pssr-upstream-20261214` (base `4af43ae3`), BC-250 (RDNA2 GFX1013).

## 1. Feasibility & Public Upscaler Pipeline Comparison

- **Native PS5 Pro PSSR cannot execute on BC-250:** Sony's `libScePsml_mfsr2` ML inference relies on PS5 Pro custom ML hardware/firmware not present on BC-250 (GFX1013). Substituted backends are **DLSS Model E** (via HelixSR / KHL1 D3D12) and **AMD FSR 4.1.2** (via KHL2 Vulkan); neither is native PSSR.
- **Public technical context:**
  - Sony's [upgraded PSSR announcement (2026-03-16)](https://blog.playstation.com/2026/03/16/upgraded-pssr-rolling-out-to-silent-hill-f-monster-hunter-wilds-final-fantasy-vii-rebirth-crimson-desert-and-more/) highlights ML-driven temporal reconstruction aimed at fine-detail stability and reduced aliasing without disclosing proprietary network weights or internal stages.
  - [AMD GPUOpen FSR ML (FSR 4)](https://gpuopen.com/manuals/fsr_sdk/techniques/super-resolution-ml/) documents ML temporal upscaling taking jittered render-resolution color/depth, unjittered (or explicitly cancelled) motion vectors, and an explicit `1x1` exposure texture (or auto-exposure), without requiring analytical reactive/composition masks.
  - NVIDIA's DLSS Programming Guide specifies jittered render-resolution color/depth, low-res motion vectors (`MVLowRes`), negative texture mip bias (`log2(render/display)`), and either `ExposureTexture` / `AutoExposure` or exposed SDR input (`IsHDR=0`) so internal luminance/history rejection operates in the network's trained dynamic range.

## 2. Observable GTA VI (`PPSA38500 01.002.001`) Render Pass & Buffer Map

Verified from live frame capture (`build/native/runs/native7-20261214-094241/passes/window-5.jsonl`, `flip=1`) and `mfsr2_dispatch` packets:

1. **G-Buffer & Motion Vectors (`1920x1080`):**
   - Depth: `0x105dd80000` (`1920x1080`, `R32F` reversed finite Z `[0.15, 10000]`, `tile=24`).
   - Motion vectors: `0xfba0e20000` (`1920x1080`, `RG16F`, `tile=27`, `curr -> prev`, jitter-cancelled, `motion_scale=[1,1]`), written by dynamic G-buffer RT4 passes (`c8cb61f8e4267bad`, `966a921c4dd306f4`, `4bc9b1d73b30545a`) and camera velocity pass (`710efe10afe7cc8e`).
   - Jitter: 32-phase Halton(2,3) (`sign(jitter.x)` strictly `<0` on even frames, `>0` on odd frames), confirmed actually applied to geometry rasterization.
   - Texture LOD: 876 mipmapped texture bindings in first 100 G-buffer draws using `image_sample`/`_b`/`_d`/`_l`/`_lz`.
2. **Half-Width Checkerboard Lighting & Sun Shadows (`960x1080`):**
   - `seq=8190` (`0x4183e7ba86403ac4`, `grid=[120,135,1]`, `th=[8,8,1]` = `960x1080`): half-width checkerboard GI/reflection pass.
   - `seq=8829` (`0x5abb859e9a02d3ab`, `grid=[240,135,1]`, `th=[4,8,1]` = `960x1080`): **half-width temporal checkerboard sun-shadow pass** evaluating `x = 2*x_half + ((frame + y) & 1)` (followed by indirect RT-shadow pass `seq=8831` `0xc2b4fc2ece21c7e5` using hardware `image_bvh_intersect_ray` and indirect spatial filter `seq=8833` `0xc2661e290f4d10aa`).
   - Deferred lighting composites (`seq=8722..8729`, `seq=9090` `0x38a06300c8e4a10d`, `seq=9093` `0x21b39374b63f4d97`) + transparencies (`seq=9182..9238`) write unexposed linear HDR `0x105c660000` (`1920x1080`, `RGBA16F`, `tile=27`).
3. **Title PSSR (`mfsr2`) Input Packet:**
   - Supplies: `color` (`0x105c660000` unexposed linear HDR, noon `p50=17.39`, evening `p50=0.0009` — a 19,000x swing), `depth` (`0x105dd80000`), `motion` (`0xfba0e20000`), `exposure` (`1x1 R32F`, noon `0.009145`, evening `~3.2..173`; `color * exp ≈ 0.16` middle gray), `pre_exposure=1.0`, `particle_mask=null`, `previous_depth=null`, `rect=[0,0,1920,1080]`, `output` (`0x10737c0000`, `3840x2160 RGBA16F`). No edge/coverage/reactive mask is supplied by the title.
4. **4K Post-Processing (`3840x2160`):**
   - `seq=9332` (`shader-61d90cfa2e845c5b.bin`): samples `0x10737c0000` **exactly once** per 4K pixel (`image_sample`, bilinear clamp-to-edge), adds low-res bloom (`0xfbbc090000` 1080p, `0xfbbbd50000` 480x270), multiplies exposure, applies filmic tonemap + fine 4K film grain into `0xfbe7340000` (`2_10_10_10 UNORM`). No multi-tap sharpening or chromatic aberration on the 4K PSSR output.
   - `seq=9347` (`shader-8331313a188faafa.bin`): single `image_sample` of `0xfbe7340000` + `64x64x32` blue-noise dither into `0x1055c20000` (`8_8_8_8 UNORM`).

## 3. 4-Stage Trace & History Convergence Findings

Captured via opt-in `KYTY_PSSR_STAGE_DIR` across synchronized noon runs (`id=510`, controlled reset `520` [1f], `527` [8f], `551` [32f], `583` [64f], `880` [pan], `920` [pan]):

- **Stage 1 (`g_dev.hlx[kOutput]`) vs Stage 2 (`r.output = 0x10737c0000`):** bit-identical (`0 / 9,175,040` mismatched pixels, `0` NaNs). Unpack writeback adds zero artifacts.
- **Stage 3 (`0xfbe7340000`) vs Stage 4 (`0x1055c20000`):** pure 10->8-bit dither (`MAE = 0.54/255`).
- **All edge jaggies originate in Stage 0 (`1080p` input) and Stage 1 (`ML reconstruction`)**, before GTA VI's 4K tonemapper runs. Zero spurious resets occurred during gameplay.

### Four Proven Root Causes

1. **Stage 0 Checkerboard Sun-Shadow Dropout × Halton Base-2 Phase-Locking (Permanent 4K Vertical Silhouette Zipper):**
   - In Stage 0 (`0x105c660000`), GTA VI's `seq=8829` (`960x1080`) evaluates only one pixel of each horizontal pair `{2k, 2k+1}` per frame according to `(y + frame) % 2`. Whenever `{2k, 2k+1}` straddles a foreground-vs-sky depth silhouette (e.g., white pole right edge `x=316` paired with sky `x=317`), the foreground pixel drops direct sunlight completely on alternating `(y + frame) % 2` rows (**6.2x luminance drop at noon**: `44.3` white vs `7.1` dark-blue ambient).
   - Because GTA VI's 32-phase Halton(2,3) `jitter.x` alternates `<0` on all even frames and `>0` on all odd frames, `sign(jitter.x)` is **100% phase-locked to `frame % 2`**. At 2x upscaling (`1080p -> 4K`), all even frames deposit into one 4K column (`x4k=633`) and all odd frames into the adjacent column (`x4k=632`), so **both DLSS (`10.93x` period-4 FFT spike) and FSR4 (`11.73x`) permanently lock onto opposite-phase 2x2-4K vertical zippers** even after 64 static frames.
2. **Unexposed Linear HDR into KHL1 DLSS (`IsHDR=1, PreExposure=1.0`, no `ExposureTexture`):**
   - NVIDIA RTX SDK licence §1 blocks rebuilding `hlx_server.exe.so` with NGX headers to bind `ExposureTexture` on AMD BC-250. Without exposure normalization, `dlss_base` sees raw HDR `17–88` at noon (and `0.0009` at evening), causing linear highlight overshoot to punch bright white pinholes through dark sub-pixel wires and erode wire continuity.
3. **Title-Side 2.00x Wind-Swaying Cable Motion Vectors (Title Limitation):**
   - On static-camera swaying wires (`104857/planes/520..531`), cable MVs are `2.00x` their true per-frame displacement (`err_0.5x = 0.00 ± 0.02 px`, `err_1.0x = +0.55 px`), while static camera panning on buildings/poles/sky is `1.00x` exact. Global MV scaling cannot fix this without breaking camera panning; it drives wavy/crimped swaying wires in DLSS and ghosting combs behind swaying wires in FSR4.
4. **Sub-Pixel `<1 px` 1080p Single-Sample Rasterization Dropout on Shallow Panning Wires (Input Resolution Limit):**
   - In `920-0-depth.raw`, shallow horizontal overhead cables rasterize as dotted `D.D.D.DD` segments alternating with sky pixels whose camera pan MV differs by `~0.85 px`, causing periodic horizontal beading across all upscalers.

## 4. Targeted Fixes Implemented

Implemented in `src/graphics/native_gpu/upscaler/{pssr_pack.s,pssr_tm_unpack_a0.s,pssrBridge.h}` and `src/graphics/native_gpu/nativeUpscaler.cpp` (both default ON on GTA VI PSSR, independently opt-out via `KYTY_PSSR_CB_SIL=0` and `KYTY_PSSR_TONEMAP_BRIDGE=0`; `pssr_edge.s` remains OFF):

1. **Depth-Gated Checkerboard Silhouette Repair (`pssr_pack.s`, bit 0, `KYTY_PSSR_CB_SIL`):**
   - Runs fused inside the existing 1080p Stage 0 color pack pass. Fast-paths `99.83%` of pixels (noon) and `99.95%` (evening) unchanged.
   - Fires **only** when horizontal checkerboard pair `(x, x^1)` straddles a major foreground-over-background depth discontinuity (`d_c > 1e-5 && d_cb < 0.5*d_c`), all three same-surface neighbors `(x, y-1), (x, y+1), (x_in, y)` match depth within `5%`, and center luma drops below `0.70 * min(L_up, L_dn, L_in)` (`88.3%` independently verified true dropouts on opposite-parity frame `520`). Restores RGB from `0.5 * (c_up + c_dn)`, preserving alpha and leaving all interior textures, text, wires, and foliage untouched.
2. **Reversible Exposed Perceptual Bridge for KHL1 DLSS (`pssr_pack.s` bit 1 + `pssr_tm_unpack_a0.s`, `KYTY_PSSR_TONEMAP_BRIDGE`):**
   - Uses GTA VI's exact same-frame `1x1 R32F` exposure texture without NGX headers: maps exposed linear HDR `u = max(0, c * exp)` strictly into `[0, 1)` via `y = sqrt(min(0.999, u / (1 + u)))` (FP16 round-trip median error `0.055%` across `[0.0001, 50]`), runs KHL1 DLSS Model E in SDR mode (`IsHDR=0, AutoExposure=0`, `flags=0x48`), and applies the exact algebraic inverse `c = clamp((y^2 / (1 - y^2)) / exp, 0, 65504)` on unpack (auto-resetting history on `>6x` instantaneous exposure jumps). Yielded automatically when KHL2 FSR4 exposure or explicit `KYTY_PSSR_AUTO_EXPOSURE=1` is active.

## 5. Matched Noon & Evening A/B Validation

All runs fixed `1920x1080 -> 3840x2160`, DLSS Model E (or FSR4 KHL2), FG OFF, `pssr_edge.s` OFF, bounded 68s, isolated saves, `MemAvailable >= 1643 MiB`, `GTT <= 11078 MiB`, `PSI <= 0.10`, `0` NaNs, `0` black frames, `0` inverse mismatches:

### Noon Synchronized 6-Way (`id=583` 64f converged + consecutive 4K flips)

| Arm | Run | `pole_p4` (FFT ratio) | `bb_p4` | Diag Wire `min / p90-10 / y_d2` | Foliage / BB Lap | Static Shimmer (sky / bb / pole) | Pack / Unpack / HLX GPU |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `dlss_base` | `pssr-vice-diag-dlss-noon-20261214-160642` | `1180.7` (`10.93x`) | `6.04x` | `21.3 / 19.2 / 1.293` | `15.39 / 11.10` | `1.40 / 1.89 / 2.27` | `0.214 / 0.417 / 4.214 ms` |
| `dlss_autoexp` | `pssr-vice-diag-dlss-autoexp-noon-20261214-160937` | `1028.5` (`8.72x`) | `8.97x` | `32.7 / 28.5 / 0.992` | `16.04 / 11.15` | `— / 1.85 / 2.52` | `0.213 / 0.413 / 3.482 ms` |
| `fsr4_khl2` | `pssr-vice-diag-fsr4-noon-20261214-161059` | `825.0` (`11.73x`) | `7.48x` | `26.2 / 21.9 / 1.165` | `13.73 / 10.30` | `— / 1.54 / 1.72` | `0.214 / 0.408 / 5.183 ms` |
| `cb_sil_only` | `pssr-vice-diag-cb-noon-20261214-163710` | **`81.8` (`0.90x`)** | **`2.19x`** | `23.1 / 26.7 / 1.570` | `15.70 / 10.74` | `1.42 / 1.97 / 1.90` | `0.237 / 0.428 / 3.424 ms` |
| `cb_autoexp` | `pssr-vice-diag-cb-autoexp-noon-20261214-163844` | `85.4` (`1.28x`) | `3.76x` | `33.7 / 26.7 / 0.975` | `15.63 / 10.91` | `— / 2.68 / 2.51` | `0.236 / 0.421 / 3.746 ms` |
| **`cb_tonemap`** | `pssr-vice-diag-cb-tm-noon-20261214-164001` | **`89.1` (`0.87x`)** | **`2.88x`** | **`19.8 / 17.4 / 1.186`** | **`16.34 / 11.08`** | **`1.28 / 2.21 / 2.75`** | **`0.237 / 0.413 / 3.377 ms`** |

- **Evening-to-noon jump stress test (`cb_tonemap`, `id=351..356`):** survived `73,500x` exposure jump (`28.23 -> 0.00038`) with `192/192` inverse match on every frame and `0` black frames (`814/815` valid samples, `0` bad). Radiometric uniform-sky fidelity: `0.99532` (vs `dlss_base 0.99920`, `fsr4_khl2 0.99199`).

### Evening Matched A/B (`replay-evening`, `id=583` + full-frame street lights)

| Arm | Run | `ps_ok` (`bad`) | `pole_p4` (ratio) | Foliage / BB Lap | Shimmer (full / sky / bb) | Pack / Unpack / HLX GPU |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| `dlss_eve_base` | `pssr-vice-diag-dlss-eve-20261214-164435` | `938/938` (`0`) | `252.2` (`9.62x`) | `8.81 / 7.61` | `1.47 / 1.38 / 1.52` | `0.212 / 0.425 / 3.597 ms` |
| **`cb_tm_eve`** | `pssr-vice-diag-cb-tm-eve-20261214-164552` | `892/892` (`0`) | **`178.7` (`5.30x`)** | `8.63 / 7.63` | `1.56 / 1.46 / 1.55` | `0.234 / 0.428 / 4.117 ms` |

## 6. Exact Verified Before/After 4K Crop Paths

Mirrored under `build/native/screens/edges-20261214/`:

- 4-stage localization & 1/8/32/64 history convergence: `static64_id583_pole_4x_4stage.png`, `history_1_8_32_64_pole_4x.png`
- Noon 6-way before/after: `6way_id583_pole_4x.png`, `6way_id583_exact_wire_4x.png`, `6way_id583_topwire_4x.png`, `6way_id583_wire_4x.png`, `6way_id583_billboard_2x.png`, `6way_id583_foliage_2x.png`, `6way_pan920_wires_2x.png`
- Evening before/after: `eve_id583_wire_4x.png`, `eve_id583_pole_4x.png`, `eve_id583_billboard_2x.png`, `eve_full_overview.png`, `eve_street_lights_1to1.png`

## 7. Blockers & Recommendations

- **Remaining blockers (not fixable inside Kyty without altering game rendering or violating licences):**
  1. Native PS5 Pro PSSR ML hardware/network cannot run on BC-250.
  2. Direct `NVSDK_NGX_Parameter_ExposureTexture` binding in `hlx_server.exe.so` remains blocked by NVIDIA RTX SDK licence §1 on AMD BC-250 (mitigated cleanly by the reversible perceptual bridge).
  3. Title-side `2.00x` swaying-cable MVs (`0xfba0e20000`) and `<1 px` 1080p single-sample wire rasterization dropout limit panning horizontal cable smoothness at 1080p internal resolution.
- **Recommendations:** Keep `KYTY_PSSR_CB_SIL` and `KYTY_PSSR_TONEMAP_BRIDGE` enabled by default on KHL1 PSSR -> DLSS and keep `pssr_edge.s` OFF. For higher-resolution testing later, 1440p internal resolution directly reduces `<1 px` wire rasterization dropout.

## 8. Private Manual Test

Separately staged in `build/native/common/AppDir-edges-manual` (binary SHA `4a0fe613e4fdf980cd6c6c8e7f8612f00a9c23063412a0a0c8c908e0963782a2`, fixed `1920x1080 -> 3840x2160` DLSS Model E D3D12, FG OFF, `pssr_edge.s` OFF, live DualSense from frame 0, working Vice Suite trainer, NO pad replay, isolated copied saves, guards `MemAvailable >= 768 MiB`, `GTT <= 11300 MiB`, `PSI <= 1.0`):

```bash
python3 build/native/watch-edges-manual.py
```

Optional live A/B opt-out (to compare against baseline without rebuilding):
```bash
KYTYPS5_PSSR_CB_SIL=0 KYTYPS5_PSSR_TONEMAP_BRIDGE=0 python3 build/native/watch-edges-manual.py
```
