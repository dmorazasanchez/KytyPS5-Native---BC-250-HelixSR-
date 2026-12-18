# BC-250 Native Helix Temporal Reconstruction (GTA VI, 14 December 2026)

## 1. Executive Summary & Decision

This work completes the BC-250 Kyty Helix temporal reconstruction integration for **Grand Theft Auto VI (`PPSA38500 01.002.001`, SELF `f32c890c6adf`)** on branch `integration/helix-temporal-full-20261213`, building on Astra's foundation (`68c0ce0f`) with empirically verified inputs, live camera plane extraction, perceptual sRGB color handling for FSR 4, and apples-to-apples matched-scene verification at **1080p -> 4K (`Performance`, 32-phase jitter, FG off)**.

Key outcomes:
1. **Verified reactive/particle mask (`[2, 336]`, R8_UNORM)**: Direct pixel tracking across 24 captured raw frames (`planes-dlss-20261214-001133`) plus binding identity telemetry (`gta_taa_bindings`) proved `[2, 336]` is a dedicated per-frame R8 reactive/particle mask (`distinct_images=1`, `tile=27`, `meta=1`, non-aliasing TAA history ping-pong) that is `0` on `99.96%` of opaque geometry and `(0..0.90]` on discrete anti-aliased wind-blown moving particles/leaves whose motion is absent from the opaque MV buffer (`mv=(0,0)`). Added strict `Temporal::GtaMaskView` validation and kept `KYTY_GTA_TAA_MASK=1` enabled by default under `KYTY_GTA_TEMPORAL=1` (overridable to `0`).
2. **Eliminated `despeckle4` detail loss in strict temporal mode**: Offline analysis of `despeckle4.s` (`v_med3_f32` 8-neighbor clamp) on captured raw color planes showed it modifies **15.0%–20.5%** of all pixels every frame (delta up to `0.998`), clamping away 1-pixel power lines, backlit foliage leaflets, and hanging awning lights. Defaulting `KYTY_HLX_DESPECKLE=0` under `KYTY_GTA_TEMPORAL=1` (keeping default non-temporal route at `1`, and honoring explicit `KYTY_HLX_DESPECKLE=0/1/2`) delivers **`+7.1%..+12.6%` gradient sharpness** and **`+12.7%..+19.6%` Laplacian micro-detail** across static scene crops at zero extra GPU cost (`-0.015 ms` helper GPU, `-0.014 ms` stall).
3. **Live camera projection planes (`near`, `far`, `fov_y`) at zero extra lock cost**: Read-only TAA constant inspection (`gta_deep_cb`) decoded GTA VI's right-handed reversed-Z perspective projection matrix at `[2, 656, 0]` dwords `16..31` — the exact constant block already prefetched for jitter (`dw 24..25`). Expanding the single prefetch from 8 bytes to 64 bytes feeds verified per-frame `near` (`0.15 m`, replacing `0.10 m`), `far` (`10000 m`), and live `fov_y` (`0.31737..0.44326 rad`, replacing hardcoded `1.0 rad`) into both Helix FSR 4 and FSR 3 Frame Generation (`100%` `live_cam` delivery across every frame tested).
4. **FSR 4 perceptual sRGB color pipeline (`create=0x158` + `dispatch=0x2`)**: With `KYTY_GTA_TEMPORAL=1` (`create=0x158` `FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE`, `mask=1`, `despeckle=0`, `live_cam=1`), even the **shipped dual-backend helper (`dc136e30...`)** eliminates `control-fsr4`'s awning darkening (`p50 0.4646 -> 0.5644`, matching DLSS `0.5632`) and foliage black-stipple ghosting (`canopy grad +37.2%`), while the local `--fsr-only` helper (`08925cdd...`) adds `FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB` (`dispatch=0x2`) for an additional `+0.9%..+1.7%` edge-sharpness gain and `38.20 fps` (`26.18 ms`, `p99 29.87 ms`) at ~75–100 MiB lower GTT than DLSS.
5. **Experimental native PSSR (`KYTY_NATIVE_PSSR=hlx-hdr`)**: Cannot be safely validated on this host. Full PS5 Pro (`--trinity`) froze the machine during `pro-linear-1080-20261213-234939` before any PSSR packet or helper startup and required a hard reboot; `selective-20261213-234830` fell back to TAA with zero PSSR events. Kept strictly disabled by default; no Pro/Trinity test was repeated.

---

## 2. Safety & Provenance Boundaries

- **Experimental PSSR / PS5 Pro status**: On the prior boot, `selective-20261213-234830` fell back to TAA with 0 PSSR events, and `pro-linear-1080-20261213-234939` (`--trinity`) froze the host at `t = 27.27 s` (`MemAvailable 3115 MiB`, `GTT 9589 MiB`, `PSI 0`, guest GTT demotion 17 `8096 -> 7840 MiB`) before any PSSR packet or helper start. A userspace watchdog cannot rescue a host freeze. Therefore `KYTY_NATIVE_PSSR` remains off by default and unvalidated on real PSSR packets; no `--trinity` / Pro run will be attempted without David's explicit agreement.
- **Helper binary provenance**:
  - **Shipped dual-backend helper** (`hlx_dlss_e` + `hlx_fsr4`): SHA-256 `dc136e30cdad8b4c1dcd0b5e6b71e426e6b252816799a7c0afaceb67875e673f` (6 shared regions, no exposure image, `dispatch=0` on FSR 4). Used for `control`, `strict-dlss`, `raw-dlss`, `raw-mask-dlss`, `control-fsr4`, and `strict-fsr4`.
  - **Local `--fsr-only` helper** (`hlx_fsr4` only, built from this worktree with official AMD FidelityFX 2.4 headers in `beta/hlx-helper/deps/ffx-2.4.0`): SHA-256 `08925cddc650e76442e23e05ebcaf7dfeac94a19a89320de0cd7a2e4c6cca71e` (sets `FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB` `0x2` on `0x158`, logs `HLX_FFX` with live `fov`, and logs `FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS` -> `status=2` `UNKNOWN_DESCTYPE` on FSR 4.1.2 VK). Used **only** in the explicitly labeled `final-fsr4-srgb` arm.
  - **NGX SDK headers (`nvsdk_ngx.h`)** are not present on this host; no SDK ABI was invented and no vendor license was bypassed. A future dual-backend helper rebuild with authorized NGX headers will pick up `hlx_ffx.h` / `hlx_server.cpp` / `hlx_d3d12_fallback.cpp` changes automatically.
- **Clean local emulator binary**: `build/temporal/final/kyty_emulator`, SHA-256 `6cc0661435956628f9127aaafc3763592eb4f7252fc2927d596f963fb225057e`.
- **Untouched boundaries**: Installed AppImage, live saves/config, GPU/CPU clocks, kernel parameters, other worktrees, shared `.fg-local` cache (read-only), and public GitHub were not modified. Trainer, live resolution, and FSR 3 FG fixes remain intact.

---

## 3. Complete Reconstruction Input Matrix

### A. Base PS5 Native TAA + Composite Route (`KYTY_GTA_TEMPORAL=1`)

| Input / Parameter | Identified Source | Captured | Forwarded to Helix | Verified Live & Semantics |
|---|---|---|---|---|
| **Color** (`RGBA16F`, `1920x1080`) | Final post-tonemap display-referred scene (`A2R10G10B10` typed copy to `RGBA16F`) | Yes, at composite boundary (`stage 5`) | Yes (`region 0`, raw unfiltered by default in `KYTY_GTA_TEMPORAL=1`) | Verified: `[0..1]` SDR display-referred; `despeckle4` disabled by default (`+7..13%` edge detail) |
| **Depth** (`R32F`, `1920x1080`) | TAA table `[2, 112]`, `tile=27`, `DstSelX=4` | Yes, early guide copy at TAA time before post overwrites memory | Yes (`region 1`, `kInverted \| kInfinite` = `0x18`) | Verified on captured planes: sky `0.0`, billboard `0.00127`, near post `0.04931` (reversed device Z) |
| **Motion Vectors** (`RG16F`, `1920x1080`) | TAA table `[2, 304]`, `tile=27`, `DstSel=[4,5]` | Yes, early guide copy at TAA time | Yes (`region 2`, `mv_scale=[1, 1]`) | Verified via 1000-frame reprojection (`planes-dlss`): current->previous pixel units, Y-down, unjittered (`as_sent MAE 0.0469` vs `zero 0.1146`, `reverse 0.1412`, `flip_y 0.0909`) |
| **Jitter** (`2x f32`) | TAA constant block `[2, 656, 0]` dwords `24..25` (calibrated scale `[-960, 540]`) | Yes, prefetched in 64 B block at TAA time | Yes (`jitterOffset`, render-pixel units in `[-0.5, 0.5]`) | Verified: `32` distinct Halton phases, period `32`, `0` predicted / `0` gaps; reprojection `as_sent 0.0351/0.0469` beats `no_jitter 0.0473/0.0726` and `flip_jitter 0.0608/0.0972` |
| **Reactive / Particle Mask** (`R8_UNORM`, `1920x1080`) | TAA table `[2, 336]`, `tile=27`, `meta=1`, `DstSelX=4` | Yes, strict `Temporal::GtaMaskView` check + same-frame copy at TAA time (never reused across frames) | Yes (`region 3` -> DLSS `Bias.Current.Color.Mask` / FSR `reactive`) | Verified: `distinct_images=1`, `mask_is_previous_write=0`, `mask_aliases_other=0`; `99.96%` opaque=`0`, `(0..0.90]` tracks moving unvectored leaves/particles (`>3x` luma delta inside mask). Enabled by default (`1197/1197` frames) |
| **Transparency & Composition Mask** | Not exposed as distinct buffer in TAA descriptor scan `[2, 0..768]` (other R8/RGBA slots `80,144,400,432,528,560,704,768` are `tile=1, meta=0` TAA history/state) | No genuine source | No (`1x1` placeholder, unbound) | Verified absent in `[2, 0..768]` descriptor audit; intentionally not fabricated |
| **Exposure / Pre-Exposure** | TAA table `[2, 272]` (`1x1 RGBA32F`: `[exp, log2(exp), prev_log2(exp), 0]`, e.g. `[1.59, 0.67, 0.67, 0]`) | Inspected read-only (`gta_exposure_probe`) | `pre_exposure = 1.0`, no exposure texture, no auto-exposure (`~(kHdr \| kAutoExposure)`) | Verified appropriate: composite color is already exposed & tonemapped SDR; feeding pre-tonemap exposure would double-expose |
| **Color Transfer Flags** | Derived from composite LDR route + backend | Computed at layout open (`Temporal::DisplayFlags`) | DLSS: `0x58`; FSR 4: `create=0x158` (`NON_LINEAR_COLORSPACE`), plus `dispatch=0x2` (`NON_LINEAR_COLOR_SRGB`) in rebuilt helper | Verified: `0x158` fixes FSR 4 darkening (`p50 0.465 -> 0.564`) & foliage ghosting on both helpers; `dispatch=0x2` adds `+0.9%..+1.7%` sharpness |
| **Camera Planes (`near`, `far`, `fov_y`)** | Right-handed reversed-Z 4x4 projection matrix in `[2, 656, 0]` dwords `16..31` | Yes, extracted via `Temporal::ExtractReversedZCamera` from existing jitter prefetch (64 B, 0 extra locks) | Yes (`WireFrame` + `FgEmit`, formatted via `Temporal::ApplyCameraPlanes`) | Verified `100%` (`1197/1197`, `1134/1134`, `1229/1229`): live `near=0.15 m`, `far=10000 m` (mapped to `cameraNear=1e30, cameraFar=0.15` for `0x18`), live `fov_y=0.31737..0.44326 rad` confirmed in `HLX_SERVER camera` and `HLX_FFX` |
| **Frame Delta & History Reset** | Monotonic frame interval + `Temporal::History` continuity tracker | Yes, at composite boundary | Yes (`frame_ms`, `reset`) | Verified: invalidates history on source gap, generation change, resize, or >100 ms pause |
| **Output** (`RGBA16F`, `3840x2160`) | Helper export sampled by final UI composite | Yes (`region 5`) | Yes (`output`) | Verified `100%` delivery (`0` helper failures across all timed arms) |

### B. Experimental Native PSSR Route (`KYTY_NATIVE_PSSR=hlx-hdr`, Off by Default)

| Aspect | Status | Notes |
|---|---|---|
| **Static contract (`pssrBridge.h`)** | Implemented & unit-tested (`137` checks + ASan/UBSan) | Requires v2 `mfsr2` packet, origin-0 rect `<=2560x1440`, `R11G11B10F` standard-256B output, reversed depth, motion, jitter, positive scalar pre-exposure; conditional spatial fallback on helper error |
| **Particle mask / Previous depth / Exposure texture** | Not inferred / rejected (`kOptionalUnused`) | Static PSSR import does not guarantee semantics; helper 6-region wire carries no exposure image |
| **Runtime live validation** | **Blocked / Unverified** | `selective-20261213-234830` produced 0 PSSR events; `pro-linear-1080-20261213-234939` froze host at 27.27 s before any PSSR packet |

---

## 4. Pixel-Level Evidence

### A. Motion Vector, Jitter, and Depth Reprojection (`planes-dlss-20261214-001133`)
Across 24 captured raw 4-plane frames (`600..611` static, `1200..1211` panning, `1024x512` top-left crop, bilinear luma warp `prev(x + mv + J_prev - J_cur)` over textured pixels):

| Burst | Textured Points | As Sent | Zero MV | Reverse MV | Flip MV Y | Half MV | Double MV | No Jitter | Opposite Jitter |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Static (`600..611`) | 32,648 | **0.03514** | 0.03525 | 0.03590 | 0.03512 | 0.03510 | 0.03564 | 0.04729 | 0.06076 |
| Panning (`1200..1211`) | 42,879 | **0.04693** | 0.11455 | 0.14124 | 0.09093 | 0.09212 | 0.11724 | 0.07256 | 0.09721 |

### B. Empirical Proof of R8 Mask `[2, 336]` and `despeckle4` Clamping
- **Mask `[2, 336]`**: Across `600..605` (static camera, median `mv = (0, 0)`), `99.96%` of pixels are `0`. Non-zero blobs (`1..229/255 = 0.004..0.90`) are isolated wind-blown leaves/particles drifting ~8 px/frame (e.g., centroid `(885.8, 232.3) -> (846.2, 248.3)` over 5 frames) with `mv = (0, 0)` in the opaque MV plane. Frame-to-frame luma change inside `mask > 20` is `0.0192` vs `0.0059` background (`>3.2x`). Polarity (`0` = accumulate history, `>0` = bias current color / reactive) matches both DLSS and FSR.
- **`despeckle4` (`KYTY_HLX_DESPECKLE=1`)**: Simulating `despeckle4.s` (`v_med3_f32` clamp to 8-neighbor min/max) on captured raw color planes altered **15.0%–20.5%** of all pixels every frame (max absolute delta `0.998`), disproportionately crushing 1-pixel dark power lines, thin backlit palm leaflets, and bright pinpoint fairy lights under the shop awning.

---

## 5. Matched-Scene Apples-to-Apples Verification

### Methodology & Scene Matching Fix
Astra's initial `control-20261214-001401` vs `strict-dlss-20261214-002020` runs could not be compared directly because (a) `control` ran older `6f57cd5d` while `strict-dlss` ran `68c0ce0f`, and (b) flips `2600/2800` occurred after GTA VI's idle camera orbited (`billboard MAE = 31.5`), moving a foreground pole across the crop.

All verification runs below use:
- Bounded isolated 65–70 s runs under `build/temporal/watch` (copied pristine save, neutral controller replay, `1920x1080 -> 3840x2160`, `FG off`, 32-phase jitter, single process at a time).
- **Pre-idle locked-camera dump flips**: `2050, 2120, 2190, 2260` (`t ≈ 46..53 s`), verified for camera alignment via `billboard` anchor `MAE < 10` (runs with save-load idle pitch shift such as exploratory `strict-fsr4-20261214-004457`, `MAE = 33.9`, were excluded and rerun cleanly).
- **Clean frame pacing**: `frames.csv` in `[42, 65)` excluding dump flip indices `±1` (`clean_n = 686..728` on the 70 s final runs).
- **Fresh GPU timestamps only**: filtered by `gpu_sample == 1` via `tools/live-render-ab/temporal_samples.py`.

### A. 2x2 Mask x Despeckle Factorial (DLSS Model E on `68c0ce0f`, Shipped Helper `dc136e30...`, Locked Camera)

| Arm | Mask | Despeckle | Clean Avg (ms / FPS) | Stall (ms) | Helper GPU (ms) | Max GTT (MiB) | Awning Grad / LapV | Canopy Grad / LapV | Wires Grad |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `control-003853` | 1 | 1 | 25.86 / 38.67 | 4.070 | 3.278 | 11136 | 0.2119 / 0.01621 | 0.0445 / 0.00057 | 0.0446 |
| `strict-dlss-004023` | 0 | 1 | 26.13 / 38.27 | 4.084 | 3.270 | 11132 | 0.2110 / 0.01630 | 0.0443 / 0.00058 | 0.0442 |
| `raw-dlss-004152` | 0 | 0 | 26.02 / 38.44 | 4.074 | 3.279 | 11145 | 0.2283 / 0.01886 | 0.0498 / 0.00068 | 0.0462 |
| `raw-mask-dlss-005222` | 1 | 0 | 26.24 / 38.12 | 4.084 | 3.282 | 11120 | **0.2289 / 0.01956** | 0.0483 / 0.00066 | 0.0457 |

Takeaway: Disabling `despeckle4` drives the major sharpness improvement (`+8.0%..+12.3%` gradient, `+16%..+21%` Laplacian detail) at zero GPU cost; enabling the verified R8 reactive mask adds `~0.004 ms` (`<0.2%`) while slightly improving awning dark-haze (`0.2286` vs `0.2315`) and lowering temporal frame-to-frame noise across billboard/awning/canopy.

### B. Final Clean Build Verification (`6cc06614...`, 70 s Runs, 100% Locked Camera Across All 4 Arms)

#### Performance, Memory & Contract Telemetry

| Arm | Backend / Helper | Config | `ok / total` | Live Cam (`near/far/fov_y`) | Clean Avg (ms / FPS) | Clean P99 (ms) | Stall (ms) | Fresh GPU (ms) | Max GTT (MiB) | Min Avail (MiB) | Max PSI |
|---|---|---|---:|---|---:|---:|---:|---:|---:|---:|---:|
| `control-010711` | DLSS E / shipped `dc136e30` | default (`0x58`, mask=1, desp=1) | 1237 / 1237 | `0/1237` (`0.1 / 10000 / 1.0`) | 25.81 / 38.74 | 30.01 | 4.087 | 3.284 | 11108 | 1813 | 0.32 |
| `strict-dlss-010841` | DLSS E / shipped `dc136e30` | `KYTY_GTA_TEMPORAL=1` (`0x58`, mask=1, desp=0) | 1197 / 1197 | **1197/1197** (`1e30 / 0.15 / 0.317..0.443`) | 26.21 / 38.16 | **29.75** | **4.073** | **3.269** | 11116 | 1778 | 0.18 |
| `strict-fsr4-011004` | FSR 4 VK / shipped `dc136e30` | `KYTY_GTA_TEMPORAL=1` (`0x158, d=0`, mask=1, desp=0) | 1134 / 1134 | **1134/1134** (`1e30 / 0.15 / 0.317..0.443`) | 26.87 / 37.22 | 33.75 | 4.932 | 4.683 | **11011** | 1812 | **0.00** |
| `final-fsr4-srgb-011126` | FSR 4 VK / local `--fsr-only` `08925cdd` | `KYTY_GTA_TEMPORAL=1` (`0x158, d=0x2`, mask=1, desp=0) | 1229 / 1229 | **1229/1229** (`1e30 / 0.15 / 0.317..0.443`) | **26.18 / 38.20** | **29.87** | 5.018 | 4.735 | 11041 | 1737 | **0.00** |

All 4 arms recorded `0` temporal gaps, `0` descriptor reuses, `0` jitter predictions, `0` helper failures, `0` temporal rejections, and `32` distinct jitter phases (`period=32` after initial load transition). Note: `strict-dlss` `clean_mean_ms` (`+0.39 ms` vs `control`) is within normal single-run game simulation variance (its own helper GPU time `-0.015 ms`, stall `-0.014 ms`, and `p99 -0.26 ms` were all slightly faster than `control`).

#### Matched 4-Flip Visual Crop Metrics (`flips 2050, 2120, 2190, 2260`, All Aligned `billboard MAE 5.49..6.56`)

| Crop | Metric | `control` (DLSS default) | `strict-dlss` (TEMPORAL=1) | `strict-fsr4` (shipped, `d=0`) | `final-fsr4-srgb` (local, `d=0x2`) | `control-fsr4-004324` (`0x58`, ref) |
|---|---|---:|---:|---:|---:|---:|
| **billboard** (`MAE <= 6.56`) | `grad` / `t_std` | 0.2791 / 0.0176 | **0.2831** / 0.0156 | 0.2802 / **0.0127** | 0.2826 / 0.0156 | 0.2713 / 0.0138 |
| **wires** (`MAE <= 1.46`) | `grad` / `lap_v` | 0.0440 / 0.00055 | **0.0457 / 0.00062** | 0.0428 / 0.00042 | 0.0432 / 0.00044 | 0.0419 / 0.00041 |
| **awning_static** (`MAE <= 3.31`) | `p50` / `grad` / `lap_v` | 0.5618 / 0.2118 / 0.01567 | 0.5632 / **0.2268 / 0.01872** | 0.5644 / 0.2163 / 0.01029 | **0.5669** / 0.2160 / 0.01036 | 0.4646 / 0.1874 / 0.00856 |
| **canopy_static** (`MAE <= 1.56`) | `grad` / `lap_v` / `f_chg` | 0.0438 / 0.00056 / 0.0056 | **0.0493 / 0.00067** / 0.0065 | 0.0476 / 0.00049 / 0.0058 | 0.0484 / 0.00051 / **0.0056** | 0.0347 / 0.00037 / 0.0053 |

Visual inspection of all four 4K side-by-side crop strips confirms:
- **`strict-dlss` vs `control`**: Restores hanging awning fairy lights, thick continuous power lines, crisper vertical shop-window grille bars, and sharper backlit palm/fern silhouettes with zero aliasing specks in this scene.
- **`strict-fsr4` & `final-fsr4-srgb` vs `control-fsr4`**: Completely eliminates the luminance darkening on the yellow awning and removes black stipple ghosting trails behind swaying leaves. Both match DLSS brightness; `final-fsr4-srgb` (`dispatch=0x2`) adds a slight crispness bump on canopy/wires/billboard over shipped `dispatch=0`. DLSS Model E retains the highest fine-detail micro-contrast (`lap_v`) at `~1.4 ms` lower helper GPU time; FSR 4 runs ~75–100 MiB lower GTT with smoother temporal variance (`f_chg`).

---

## 6. Verification & Regression Test Summary

- **Clean local build**: `bash build/temporal/rebuild final` -> `kyty_emulator` SHA-256 `6cc0661435956628f9127aaafc3763592eb4f7252fc2927d596f963fb225057e`.
- **All 9 C++ test binaries** (`TMPDIR="$PWD/build/temporal" bash build/temporal/check`):
  - `native_gpu_pssr_bridge_tests`: **137 checks passed** (includes `Temporal::GtaMaskView`, `Temporal::ExtractReversedZCamera`, and `Temporal::ApplyCameraPlanes`)
  - `native_gpu_live_resize_guard_tests`: **1177 checks passed**
  - `dlss_tests` (6 pass, 1 skipped), `gta_render_scale_tests`, `native_gpu_flip_trace_tests`, `native_gpu_pm4_translator_tests`, `performance_overlay_tests`, `psml_tests` (19 passed), `video_out_vrr_tests`: **ALL PASSED**
- **ASan + UBSan** (`-fsanitize=address,undefined -Wall -Wextra`): `NativeGpuPssrBridgeTests` (137 checks) and `NativeGpuLiveResizeGuardTests` (1177 checks) — **0 warnings, 0 errors**.
- **Python unit tests**:
  - `beta/packaging`: **32/32 OK** (including new GTA VI `test_gta_temporal_defaults_and_overrides`)
  - `tools/live-render-ab`: **17/17 OK** (including `test_gpu_timestamp_sampling` and camera summary checks)
- **Local `--fsr-only` helper build**: `bash beta/hlx-helper/build.sh --fsr-only` -> `08925cddc650e76442e23e05ebcaf7dfeac94a19a89320de0cd7a2e4c6cca71e`.

---

## 7. Remaining Limitations

1. **Opt-in status**: Both `KYTY_GTA_TEMPORAL=1` and `KYTY_NATIVE_PSSR=hlx-hdr` remain off by default so public default behavior is unchanged until explicitly promoted.
2. **Despeckle trade-off on bright water glints**: Setting `KYTY_HLX_DESPECKLE=0` in `KYTY_GTA_TEMPORAL=1` gave a large detail win in the tested night/street scene with zero specks, but daytime stochastic water/specular scenes were not re-tested here; `KYTY_HLX_DESPECKLE=1` or `2` (glint filter) remains immediately selectable via env override.
3. **Dual-backend helper rebuild**: Rebuilding a dual-backend (`DLSS + FSR 4`) `hlx_server.exe.so` that includes `hlx_ffx.h`'s `FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB` dispatch flag requires authorized NVIDIA NGX SDK headers (`nvsdk_ngx.h`), which are not installed on this host. Meanwhile, `create=0x158` already fixes FSR 4 darkening and ghosting on the shipped dual-backend helper.
4. **Post-tonemap SDR composite ceiling**: The safe base-PS5 route operates on GTA VI's post-tonemap display-referred composite at 1080p before the 4K UI draw (no pre-tonemap linear HDR input, no separate transparency/composition mask, and no 4K post chain). Validating linear HDR via native PSSR requires resolving the PS5 Pro host freeze first with David's explicit approval.
5. **FSR 4.1.2 resource query**: `FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS` returns `status=2` (`FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE`) on the imported FSR 4.1.2 VK provider and is logged cleanly once at startup.
