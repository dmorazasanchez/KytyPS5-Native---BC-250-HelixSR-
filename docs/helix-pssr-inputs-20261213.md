# PSSR and temporal reconstruction inputs for Helix on BC-250 (2026-12-13)

Branch `integration/helix-pssr-inputs-20261213`, on `8a365311` (integration/helix-image-live-20261213: v0.1.8 core,
the opt-in VRR anchor / direct detile / trace fixes, the live-resize generation guard, image probe, A/B staging).

**Nothing here was run in the game.** The evidence is of four kinds:
- the source code;
- static reads of GTA VI's executable (01.002.001, SELF `f32c890c6adf`, read only, through `tools/upscaler-scan`;
  no game bytes are in any commit);
- unit, regression and selector tests;
- the packaged launcher's dry run (`--check`, which exits before the emulator starts).

No picture-quality or performance result is claimed. Those need the staged runs in §6, with the player present.

**Correction to the previous report.** `~/Applications/KytyPS5-current.AppImage` points at the v0.1.6 file name, but
that file is v0.1.8: both AppImages hash to `da0dfd5dfa3235832e55b84b514bac3feca070c58ded5b953053036518394553`. The
earlier haze reports therefore came from v0.1.8. `docs/helix-image-live-20261213.md` is corrected.

## Summary

| Item | Result | Default |
|---|---|---|
| PSSR packet, version 2 | libPsml now carries every dispatch input the Request had no room for: previous depth, particle mask and bits, encoding, depth range, motion offset and gamma, sharpness, the context's colour space and the title's flags. It also records what the library found (present / issues). A non-finite jitter, motion scale or Psml pre-exposure makes the dispatch spatial-only. Version 1 callers and the existing error codes are kept. | on (only Pro-mode titles call PSML) |
| Host PSSR in native mode | **Bug fixed.** `ProcessPssr` ran the host renderer's PSSR even when the native GPU path is the primary renderer, unlike every draw and dispatch handler. That rendered the frame twice, from texture-cache copies of GPU-written images. It now returns there. | on |
| PSSR packet on the native GPU path | **Was silently dropped.** The GPU's CP skips the NOP, so the PSSR output image was never written. It is now noted once. `KYTY_NATIVE_PSSR=probe` logs every input's descriptor and a verdict. `=linear` writes a bicubic upscale into the output through the title's T#s, behind full barriers, when strict checks pass. | note only; probe/linear opt-in |
| Temporal PSSR → HLX bridge | Not implemented. §2 lists its blockers. The probe reports per packet whether it would qualify (`temporal_refusals`). | — |
| 32-phase evidence | The image probe now reports the jitter sequence's period, distinct offsets and mean per size, for the TAA route and the PSSR packets. `KYTY_GTA_JITTER32=1` should show 32 / 32 / ~0. | opt-in (`KYTY_GTA_IMAGE_PROBE`) |
| TAA binding identities | Per invocation, from the title's own table, with no addresses logged: whether the history read is the previous write, and whether the R8 [2,336] "mask" is stable, the previous write or another binding. | opt-in (probe) |
| GTA VI Pro-path facts | Static stores at its one PSML call site: no particle mask, bits, encoding or sharpness; motion offset 0; motion scale (1, 1); flags = reverse depth. Pre-exposure and depth range are set at run time. (§1.2) | — |
| Staged arms | 15 isolated arms at 1080p → 4K, FG off. The base route on both backends gets probes, mask/despeckle/jitter controls and a live in-place step to the same size. Three PS5 Pro arms have the render size pinned to 1920x1080 (probe, linear, exploratory selective hook). | — |
| Helper / wire | Unchanged: six regions, no exposure region. The helper cannot be rebuilt here: no NGX SDK headers on this machine (filesystem searched), and none were guessed. | — |

Commits (on `8a365311`):

| Commit | What it does |
|---|---|
| `6e6dcc5a` | packet v2 |
| `3e1c695d` | host command processor reads v2, native-mode guard |
| `30ebf8c8` | native R_PSSR note / probe / linear, `pssrBridge.h` |
| `4a45b53c` | jitter phases and TAA bindings in the probe |
| `c1e81cc9` | selector forwarding and the analyser |
| `131680ae` | the pssr-inputs arm set |
| `2f676437` | the exploratory selective-hook arm |

The report itself is in a separate commit.

## 1. PSML / PSSR inputs: what exists, what is carried, what is forwarded

### 1.1 Sources of the ABI

No Sony PSML header exists on this machine. It is part of the PS5 SDK and cannot be obtained here, so none is
guessed. The offsets rest on two independent local sources that agree:
- the HLE structs in `src/libs/libPsml.cpp` (upstream Kyty, with static asserts);
- the `tools/upscaler-scan` PSML_ABIS catalogue, whose store checks pass against the titles' executables. For GTA
  VI the state is `static_layout_verified`.

The legacy layout comes from a Demon's Souls dispatch capture. The mfsr2 layout comes from a reverse-engineered header
("no real dispatch captured yet"). So the field **names** and **offsets** are checked, but what `previous_depth`,
`particle_mask/bits`, `encoding`, `depth_range`, `motion_gamma`, `sharpness` and `color_space` **mean** is not.
They are carried for diagnostics and never forwarded.

### 1.2 GTA VI 01.002.001: the block its Pro path fills (static)

There is one call path: 0x62e6c60 → 0x43875a0 → the `GetDispatchPackets` import. The block is at `rbp-0xb0`.

| Field (offset) | Stored value |
|---|---|
| output / color / motion / depth (0x00–0x18) | descriptors from the frame's resource table |
| exposure (0x20) | a descriptor, or null when absent (`test rax; je`) |
| particle_mask (0x28) | **null** (`xor edx,edx`) |
| pre_exposure (0x30) | 1.0, or 1.0 / a state value when a state flag is set (run time) |
| x, y (0x34) | 0, 0 |
| width, height (0x3c) | the state's render size (run time) |
| jitter (0x44) | a per-frame table entry (run time) |
| motion_scale (0x4c) | **(1.0, 1.0)** (rodata constant) |
| motion_offset (0x54) | **(0, 0)**, so libPsml does not mark the dispatch spatial-only |
| depth_range (0x5c) | 8 bytes from the frame state (run time); meaning unknown |
| reset (0x64) | 1 on the first frame, else a frame-state byte |
| reserved / encoding / particle_bits (0x65–0x67) | **0 / 0 / 0** |
| flags (0x68) | **1**: reverse depth only (no auto exposure, no dilated motion) |
| sharpness (0x6c) | **0** |

So GTA's PSSR route gives colour, depth, motion, an optional exposure texture, pre-exposure, jitter, reset, the render
rectangle and depth range. **It has no particle/reactive mask and no previous depth.** The PSSR route offers no mask
that the TAA route lacks. `psml_tests` encodes this block, which stays temporal.

### 1.3 Input matrix

"Carried" means present in the R_PSSR packet. "Host" is Kyty's Vulkan renderer (`renderPssr.cpp`): DLSS through NGX
needs an NVIDIA driver, and FSR through `amd_fidelityfx_loader_vk.dll` is a Windows DLL, so on BC-250 Linux both
fall back to linear. "Native" is the BC-250 native path. "Verified" means observed in a run.

| Input | PSML (Psml / legacy) | mfsr2 | Carried | Host DLSS | Host FSR | Native | Verified at run time |
|---|---|---|---|---|---|---|---|
| colour | slot 1 | slot 1 | v1 | `Color` | `color` | linear: source; probe: shape | no |
| depth | slot 4 | slot 3 | v1 (+ usability check) | `Depth` | `depth` | probe; temporal: would need | no |
| motion | slot 2 | slot 2 | v1 (+ check) | `MotionVectors` | `motionVectors` | probe | no |
| exposure texture | slot 5 | slot 4 | v1 (+ check) | `ExposureTexture` | `exposure` | probe | no |
| pre-exposure | 0 → 1; non-finite → spatial | must be > 0, finite | v1 | `DLSS.Pre.Exposure` | `preExposure` | probe | no |
| previous depth | slot 3 | — | **v2** (+ check) | not forwarded | not forwarded | probe | no (meaning unknown) |
| particle mask / bits | — | 0x28 / 0x67 | **v2** (+ check) | not forwarded (not mapped to bias) | not forwarded (not mapped to reactive) | probe | no (meaning unknown) |
| jitter | yes | yes | v1; non-finite → spatial | `Jitter.Offset` | `jitterOffset` | probe + sequence evidence | no |
| motion scale | yes | yes | v1; non-finite → spatial | `MV.Scale` | `motionVectorScale` | probe | no |
| motion offset | ≠ 0 → spatial | ≠ 0 → spatial | **v2** value | — | — | probe | — |
| motion gamma | ∉ {0,1} → spatial | — | **v2** value | — | — | probe | — |
| depth range | — | 0x5c | **v2** | not forwarded (assumes [0,1]) | not forwarded | probe | no |
| encoding / dilated | — | ≠ 0 → spatial | **v2** | — | — | probe | — |
| reverse depth / auto exposure | bits 15/16 | bits 0/1 | v1 flags; **v2** raw flags | `DepthInverted` / `AutoExposure` | same | probe | no |
| reset | param | param + first dispatch | v1 | `Reset` | `reset` | probe | no |
| render rectangle | x, y, w, h | x, y, w, h | v1 | subrect base | needs x = y = 0 | linear needs x = y = 0 | no |
| sharpness | — | 0x6c | **v2** | not forwarded | not forwarded | probe | no |
| colour space | — | context | **v2** | DLSS always `IS_HDR` | FSR always HDR | probe | no (0/1 meaning unknown) |
| VR lookup / view depth / pass-through | → spatial | — | **v2** present bit | — | — | probe | — |

Backend acceptance (vendor docs read 2026-12-13):
- **FSR 4 ML.** Reactive and transparency masks are optional: "FSR4 no longer requires ... either a Reactive mask
  or a Transparency and Composition mask, though they may still be provided". Whether FSR 4 uses them is **not
  stated**. Exposure: pre-exposure divides the input, exposure multiplies the pre-exposed value. Motion vectors run
  current → previous in input pixels, with no jitter. Jitter is in unit pixel space. Its recommended sequence for
  2.0x (1080 → 4K) is Halton with **32 phases**, the same count as `KYTY_GTA_JITTER32`. There are non-linear colour
  flags at creation and per dispatch.
- **DLSS (Streamline guide).** Exposure is optional and "strongly advised" when a proper one exists. Bias current
  colour: 1 "completely reject history". Jitter is in pixel space. The guide lists presets K/M/L and calls E/F
  "legacy". HLX DLSS is Model E. The NGX programming guide PDF could not be read as text here.

Neither backend's use of a mask justifies mapping the particle mask to reactive or bias. Both libraries keep it
unforwarded.

## 2. PSSR on the native path: what was wrong, what is safe now, what a Helix bridge still needs

Found and fixed:
1. **Double rendering.** `CommandProcessor::ProcessPssr` had no `NativeGpu::PrimaryRendering()` return, unlike every
   draw and dispatch handler. In Pro mode on the native path, the host Vulkan renderer would have run PSSR from its
   texture-cache copies of images the GPU had written. Fixed in `3e1c695d`.
2. **Silent skip.** The translator dropped the R_PSSR NOP, so the title's post passes read a never-written output
   image. Now the first packet is always reported (`native labels: a PSSR packet ...`, plus a `pssr_packet` event).

Added, opt-in (`KYTY_NATIVE_PSSR`, `pssrBridge.h`, forwarded by the selector only as `probe` or `linear`):
- `probe`: one bounded JSON line per packet kind (the first 8, every 300th, and any change). It holds:
  - each input's shape (format, size, tile, type, levels, DCC, swizzle), with no addresses and no guest reads;
  - the v2 fields;
  - `jitter_seq`: range, period, distinct offsets, mean;
  - the linear and temporal verdicts.
- `linear`: `scale4_a0` (the existing 5-tap bicubic stand-in) from colour into output, through the title's T#s.
  - Placed at the packet: `FLUSH_AND_INV_CB_META`, `FLUSH_AND_INV_DB_META`, `CS_PARTIAL_FLUSH`, then the fence
    barrier (cache flush/invalidate at end of pipe, waited). After the dispatch: flush and barrier again, then the
    title's SH registers are restored. No gate, nothing after the dispatch.
  - Runs only when every check passes:
    - gfx ring, not in COND_EXEC, a fence available;
    - output 2D one level, 11_11_10 float, standard 256B, no DCC, RGB in order;
    - colour 2D at level 0 in a PSSR format;
    - rectangle at the origin and inside the colour image; no aliasing;
    - render ≤ 2560x1440 and output ≤ 3840x2160.
  - Otherwise the packet stays a skipped NOP and the reason is logged.

What this is for: it proves the output write, the synchronisation and the format on the GPU path, the same placement
a temporal bridge would use. It is not a quality route.

**Temporal HLX bridge: blockers.** None is solved by code alone.

| # | Blocker | What closes it |
|---|---|---|
| 1 | Pro mode on the native path has never run here. It adds 1216 MiB to the guest memory budget (`kernel/memory.cpp`), and GTA's Pro render-target pool is 852 MiB against base 728 MiB. | `pro-probe-1080` with the memory watch |
| 2 | The Pro render size: 0x62e6b90 picks {0.769, 0.667, 0.588, 0.5} × 4K by mode, a mode outside 1..4 gives 4K, and 4K at mode 3 gives 2240x1260. Mode 1 renders 2953x1661, which is past the 1440p scope. | the staged pin to 1920x1080 (test only, run directory only) |
| 3 | PSSR jitter and motion conventions: `pssr.h`'s "pixels, y down" is upstream's assumption. GTA passes motion scale (1, 1), so the units are unknown. | the `jitter_seq` verdict, then an image calibration like the TAA route's (`TaaCalibration` on the PSSR inputs) |
| 4 | Colour domain: the PSSR input sits before post (probably linear HDR). HLX would need HDR flags and an exposure whose texture semantics are unknown, and the colour-space field's meaning is unknown. | probe shapes, plus an A/B of HDR flags with and without exposure |
| 5 | Cost: on the Pro path post runs at 4K after PSSR, more GPU work than the base composite route (post at render size). | `frames.csv` of `pro-linear-1080` against `taa-*-1080` |
| 6 | Exclusivity: the TAA composite route and a PSSR bridge must never both run. The Pro arms use the title's own upscaler setting, so no HLX composite arms. | a bridge must turn the composite route off for its session |
| 7 | Lifetime: PSML context release, a reset per context id, and the FG guides (which come from TAA boundaries). | implementation, after 1–6 |
| 8 | Unrelated graphics: Pro mode may change presets, RT and LOD, not just the upscaler. | `pro-selective-probe-1080` (below) shows how much a selective hook keeps |

**Selective hook (exploratory).** The user's patch collection has "PS5 Preset on PS5 Pro with TAA" (disabled). It
redirects 44 rel32 references of one global byte, which the renderer compares with 1 (the Pro preset). Four sites are
in the renderer's upscaler functions (0x62e5ee0, 0x62e6750, and the PSSR call builder 0x62e6c60, which takes its PSSR
branch only on that compare). `pro-selective-probe-1080` applies the other 40 sites, which should mean base graphics
with the Pro flag kept on the upscaler path. What it really changes is **unknown**. It is a probe arm: PSSR packets
present or not, TAA invocations alongside, memory.

## 3. Base TAA route (the production route): inputs

| Input | Identified | Captured | HLX FSR 4 (VK / D3D12) | HLX DLSS (VK / D3D12) | Verified | Notes |
|---|---|---|---|---|---|---|
| jittered HDR colour, before post | [2,208] RGBA16F | at TAA, but HLX takes the post-processed composite scene | — | — | captures 11-26 | a route reconstructing here would hand a 4K image to a post chain sized at render resolution. Only the Pro/PSSR path sizes post at the output. |
| display-referred scene | composite, format 50 | despeckled copy | `color` | `Color` | captures | despeckle arm |
| depth | [2,112] Z32F | early copy | `depth` | `Depth` | format | |
| motion | [2,304] RG16F | early copy | `motionVectors` (1, 1) | `MotionVectors` | calibrated at 1080 | |
| history read / write | [2,432] / [2,528] | **new: identity probe** | — | — | **pending run** | a ping-pong proves the pair |
| R8 image | [2,336] | `KYTY_GTA_TAA_MASK=1` (launcher default) | `reactive` | `Bias_Current_Color_Mask` | **pending** | the new probe tells whether it is TAA history state (then it is not a per-frame reactive mask); maskoff arm |
| exposure | [2,272] 1x1 RGBA32F | probe | not fed | not fed | values: probe | applying it to the display-referred composite input would apply exposure twice (unchanged) |
| jitter | [2,656] | per TAA | `jitterOffset` | `Jitter_Offset` | 1080 calibrated | **new: period, distinct offsets, mean** |
| previous depth, disocclusion, transparency | none found | — | — | — | — | |
| camera cut / reset | pause, upscaler or level change | `0x718` | `reset` | `Reset` | code | |

No synthetic masks were added (the rule is no extra GPU work by default). The default is unchanged; only probes were
added.

## 4. Build and tests

`final/` was built from `131680ae` (clean). Core sources are identical at HEAD; later commits touch tools and docs
only. Tool: `~/kyty/build/helix-pssr-inputs-20261213/relink.py`, the previous tool plus two read-only additions:
- a library the cache never built (the gtest archive) is compiled into the output;
- a submodule source missing from this worktree comes from the cache's identical, unchanged copy.

The cache stays read-only and is checked clean and valid before each build. 67 objects were recompiled. No AppImage
was built or installed.

| Output | SHA-256 |
|---|---|
| `kyty_emulator` (`v0.1.8-preview-131680ae`) | `9bdadf902df273aa730fcd602ed9027b94c9b2410c096715c86a48dfbc1cce14` |
| `psml_tests` | `f7f12d6408783e42f729f7a74c4c54670257b339a0b67a507d88658a87d43666` |
| `native_gpu_pssr_bridge_tests` | `0ef0bd7522e439e546253a81a2714bc1ec698823c8eef93be62703fc7e9c68db` |
| `native_gpu_live_resize_guard_tests` | `fecada2249d28335e18a06e2d51a1c1949d74fc0ef91e4615f54aa9658bc58d9` |
| `native_gpu_pm4_translator_tests` | `25df64dc20f1e5a35203885032655ce9a3d521f7949626dbd30086ffabc15522` |

| Suite | Result |
|---|---|
| `psml_tests` | 19 passed (5 new; 2 updated for the v2 size) |
| `native_gpu_pssr_bridge_tests` (new) | 97 checks; also under ASan/UBSan |
| `native_gpu_live_resize_guard_tests` | 1177 checks (JitterPhases new; mutation-checked: the 2P rule after a gap, the gap, the centring threshold); ASan/UBSan |
| `native_gpu_pm4_translator_tests` | all passed (R_PSSR test new: nothing emitted by default) |
| `dlss_tests` | 6 passed, 1 skipped (no NGX here) |
| `gta_render_scale_tests`, `video_out_vrr_tests`, `performance_overlay_tests`, `native_gpu_flip_trace_tests` | pass |
| Selector: helix-image (+ `KYTY_NATIVE_PSSR`), pacing, winmap, hlx skip guard | 26 OK |
| `test_live_render_ab` | 13 OK (3 analyser cases and 2 staging cases new) |
| Changed core files | same warning counts before and after |

Not run: any game, the full ctest set, the helper (it cannot be rebuilt here), `fsr_tests` (a Windows-only target).

## 5. Staged runs

Stage: `~/kyty/test-runs/helix-pssr-inputs-20261213/` (`STAGE-MANIFEST.json`). The test core is
`9bdadf90…`; the control is the public v0.1.8 core `4a058ec2…`. The save is restored before every run; patches are
applied to each run's own copy. Launch with `python3 -I launch.py ARM` (`--check` is the dry run). All 15 dry runs
exit 0 (`staged-dry-runs.txt`). Each had its switches checked:
- `KYTY_NATIVE_PSSR` forwarded;
- `--trinity` passed on the Pro arms;
- jitter-base uses the `-j0` preset patch, the others `-j1`;
- mask and despeckle as intended;
- the pin and selective mods only in their runs.

| Arm | Purpose |
|---|---|
| `pub-{dlss,fsr4}-1080` | control: v0.1.8 as shipped |
| `taa-{dlss,fsr4}-1080` | production route, probes on (32-phase, bindings, exposure) |
| `taa-…-1080-maskoff` / `-nodespeckle` | input knobs at the same size |
| `taa-…-1080-jitter-base` | `KYTY_GTA_JITTER32=0`: the phase detector's control (expect a period ≠ 32) |
| `taa-…-1440-inplace` | Quality start, live step to 1080 with the same output (in place) |
| `pro-probe-1080` | PS5 Pro, PSSR packets logged, render pinned to 1080; output **not** written (expect a broken picture; this proves dispatch and inputs) |
| `pro-linear-1080` | same, with the native bicubic write (proves the output path; not a quality arm) |
| `pro-selective-probe-1080` | exploratory selective hook (§2) |

Order:
1. The base arms first, in A B B A pairs at the same spot. Compare `taa` against `pub`, then maskoff, nodespeckle and
   jitter-base against `taa`, for each backend.
2. Then the in-place step.
3. The Pro arms only with the player present, and stop at the first sign of memory pressure.

Analyse each run:

```
python3 -I tools/live-render-ab/analyze_live_log.py RUN/game.log RUN/upscaler-events.jsonl --json RUN/summary.json
```

Use `--jitter-period 0` for the jitter-base arms. Use `compare_crops.py` for the screenshots.

What settles what:
- **32-phase.** `jitter_phases` absent with period 32 and 32 distinct offsets at every size, including after the live
  step. The jitter-base arm shows another period.
- **History identities.** `history_read_is_previous_write ≈ invocations`.
- **The mask.** If `mask_is_previous_write` or `mask_same_as_previous` dominates, it is TAA state, not per-frame
  reactivity. Then the maskoff arm decides the default.
- **PSSR.**
  - `pssr_packet` lines exist with `version 2, source 3`, and their shapes match §1.2.
  - `temporal_refusals` lists what a bridge still lacks.
  - `jitter_seq` gives the Pro route's jitter period and range.
  - `linear_refusals` is empty on `pro-linear` when its write path is valid.

Decision rule (unchanged): no default changes until a knob wins in both orders, by the crop metrics and by eye, with
the HLX share ≈ 1 and no frame-time regression.

## 6. What remains

- A temporal PSSR → HLX bridge: §2 blockers 1–8, in that order. Code can follow only once the probe runs show the
  inputs (shapes, jitter, units) and the Pro path's memory and cost.
- Any forwarding of previous depth, particle mask, depth range or colour space: needs evidence of their meaning,
  either a vendor source or a run that measures it. None exists here.
- An exposure region on the wire: only for a reconstruction before post (the PSSR route). Adding one needs a helper
  rebuild, which needs the NGX SDK headers; they are not on this machine. FSR 4 VK/D3D12 would take it as `exposure`
  and DLSS VK/D3D12 as `ExposureTexture`, keeping the wire compatible through the layout's region count.
- GTA VI Ultra Quality (1656p) and DLAA remain excluded. FG comes after the base results.
