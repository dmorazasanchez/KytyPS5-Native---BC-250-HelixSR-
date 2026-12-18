# BC-250 graphics integration, 15 December 2026

This is the implementation record for the [original audit](upstream-audit-20261215.md), based on `b590d2bb4`. All results below are host-side. No game, graphics driver workload, actual helper, presenter or trainer was exercised. The work stayed in the audit checkout. No installed or running build, saves, user settings or system configuration were changed.

## Phase 1 — display DCC and Helix safety

* **Display DCC** (`6d0cb34bf`). The PM4 source patch has the same stable patch ID as `45b852624`. A new two-source, three-label fixture failed on the baseline at the per-source callback assertion. It passes with the fix in both translators. It checks descriptor and metadata references after re-registration, both copy orders, DCC6/7 changes in isolation, repeated observations and unrelated or absent metadata.
* **Composite admission** (`7b48f0bee`). Observe the configured SDR/HDR variant even during cold startup. An incompatible ready layout requests retirement. Both table and non-table paths require the matching single-use TAA capture, render generation, import generation, dimensions, healthy connected helper and open admission. Guest descriptor reads occur outside the producer lock. Check again before adoption and publication. A privately built job needs its exact ID, CPU gate, reference, gated snapshot and success flag before the worker can see it. Guides alone or a stand-in cannot redirect a draw.
* **Failure after translation.** A composite waits for Done. A GPU conditional guards the HUD dispatch and a second conditional guards the two PS user-data changes. A failed job runs the original draw with its original input. The title registers are restored, history reset on failure and the failed pair discarded. The title's earlier TAA bypass may already have run. This fallback does not reconstruct that earlier TAA pass.
* **Last GPU use.** Early copies and final consumers have separate reservations for each of 64 slots. A unique full-width token survives 32-bit gate wrap and reconnects. A tracker follows early copies, post-gate unpack/history and inspection, or the final composite draw. Only a reached, uncanceled exact token clears the use. Early guide writers remain pinned on a missed draw. HUD writers, guide readiness, the existing PSSR output and title consumer proofs, and presenter ownership have independent lifetimes.
* **Retirement.** The worker closes admission, waits for gated work, PSSR readers and all outstanding uses, then marks the device unavailable before dropping the lock for peer and driver calls. The `hlx_drain` log reports generation, count, retained bytes, oldest tracked use and drain time. Ten seconds can turn FG off. No elapsed time, later queue completion or restart count releases an import. A missing callback may permanently pin the generation. With outstanding imports, missing socket peer exit proof (including unavailable `SO_PEERPIDFD`), failed unmap or failed free quarantines uncertain handles and blocks fixed-address reuse until process exit. This can prevent a live switch on unsupported hosts. There is no forced-free fallback.

No changes to title hashes, KHL1/KHL2 layouts, live render and FG preset lists, launcher boot policy, HUD assets, presenter, menu, trainer or save paths. Existing PSSR and TAA routes remain separate. Verify successful and failed live transitions on hardware before deployment. The extra EOPs and waiting for Done can cost frame time.

## Phase 2 — independently selectable experiments

The fast translator and CPU layout settings already existed. Their defaults are unchanged. The new label control is off by default. `d65cf98c3` adapts a subset of the upstream look-ahead. `9f91171a4` passes the control through the relocated selector and adds a guard for paired measurements.

For **every** planned arm, including control, set `KYTYPS5_UPSTREAM_AUDIT=1` at selector entry. Pin `KYTY_PRESENT_DIRECT_DETILE=0`, `KYTY_AMM_WINMAP=0` and `KYTY_DMEM_WINMAP=0` in the harness too. The selector reapplies these after resolution, clears batch/range overrides and also enforces them for a delivered label opt-in. The guard does not change unrelated installations or replace checking the final environment. Abort if any blocked feature engages.

| Arm on a host with at least 16 logical CPUs | KYTY_NATIVE_GPU_TRANSLATE_FAST | KYTY_NATIVE_GPU_LABEL_AHEAD | KYTY_THREAD_LAYOUT | KYTY_GUEST_CPU_THREADS |
| --- | --- | --- | --- | --- |
| Control | 0 | 0 | host | empty |
| Fast translation only | 1 | 0 | host | empty |
| Label look-ahead only | 0 | 1 | host | empty |
| CPU layout only | 0 | 0 | 1 | empty |

Use explicit values in a disposable selector environment. The launcher can omit layout `1`. Record the delivered environment and actual per-thread affinity including audio. Preserve smaller-host defaults and measure those hosts separately. Keep manual overrides and boot files out of the experiment.

**Label semantics.** With native waits and direct runs enabled, predict a matching 32/64-bit memory wait within 16 packets of a whole label release. Cross only plain NOPs and supported SH/context writes. Stop on other producers, control flow, predicates, flip markers or ambiguous waits. Keep the extra CPU write-back in the translated copy until the normal local-write and wait logic removes it. A missed prediction materializes the run inline with the required bits at the original release, including a split or skipped wait. There is no late flush over a held segment. Compare predictions and fallbacks with stripped write-backs, actual IB2 calls, direct dwords, segments and CPU waits. Zero predictions or zero additional direct reuse cannot establish a benefit.

### Measurement protocol for a future authorized session

1. Use isolated data after the current session ends, with no live saves. Record the executable digest, build, driver, topology, memory policy, clocks, launch environment, scene/camera and display cadence. Preserve watchdogs and external stop limits. Hold output, backend, FG, pacing, streaming and every other selector option fixed within a pair.
2. First compare identical offline streams and refusal state. Include ACBs, split waits, long and short runs, changing writability and tracker offsets. For fast translation require equivalent results and committed state. For label changes expand direct runs and compare ordering, effective writes and waits. Test the combination only after the single-factor comparisons.
3. Alternate AB and BA after equal warm-up for at least three measured pairs per arm and scene. Separate fixed refresh from VRR, TAA from mode 5, and real-only from FG. Include CPU-heavy pans, streaming, UI, cuts and repeated drains. Record hashes of matched frames, translation time, queue stalls, EOP and split counts, migrations, GPU pass times, real FPS, generated/repeated counts, p50/p95/p99 intervals, input latency, GTT, MemAvailable and full PSI. Report paired deltas and spread. Require repeatable benefit outside run variability without a correctness, latency, tail or memory regression.
4. Keep the live start guards of at least 900 MiB available, 640 MiB after estimated cost, 1024 MiB GTT margin and full PSI avg10 below 5%. Recheck after draining, before actual guide and presenter allocations. Preserve the 512/768 MiB running floors, pressure pause, stable resume and stricter limits. Abort on faults, watchdog events, resource overlap or unrecovered growth. No default change follows from synthetic timings.
5. Apply the [full release gates](upstream-audit-20261215.md#proposed-validation-and-release-gates) before deployment. Include DCC mode changes and GT7/GTA controls, all three mode-5 renders with DLSS and FSR 4 at 4K output and FG Off/2160/1440, and the five supported TAA output/FG combinations plus Off. Check bidirectional and combined changes, rejected sizes, allocation failure, missing KHL2, rollback, distinct parent proofs, HUD pairing, pending-real drain, trainer and menu. Verify fixed-output and 4K physical source with reduced logical extents. Check no session-only switch persists across restart.

## Phase 3 — HDR reconstruction deferred

The tested PPSA38500 01.002.001 profile identifies executable SHA-256 `f32c890c6adfd788ef3ec01035498dc3a3f4c6d4a93098e321091de68c078772`. Its TAA shader is `be611ec637b50b49`, its SDR table composite is `ff9ad6962ce37a33` and `72d4117c259f8461` is an HDR **upscale** pass reading format 36. None establishes a PQ display chain. The mode-5 SDR path already takes the RGBA8 scene at blit `8331313a188faafa` before UI. An internal HDR signal cannot establish the presentation encoding.

Upstream's UI blend `b5196ef797c3effc` and PQ composite `7012ebb0c0343d64` refer to `4a8b2d1dc72d7f8320b98a61293cd9a0aad3a99d61b375e4a99e436afc13f3b1`. Its replay excludes the Helix composite route. There is no matching local live-executable capture and test evidence for this sequence. No new hashes, replay, format inference or HDR defaults were imported. Keep `KYTY_NATIVE_HDR_COMPOSITE=0` on the consolidated route.

All four upstream storage locations at 0xD000, 0xD200, 0xD800 and 0xF800 overlap local early tables occupying [0xB000, 0x10000) at 64 × 320 bytes. The upstream 4K snapshot alone would cost 33.8125 MiB including padding, even at reduced FG size. A future design needs separate aligned storage, static bounds across every slot, a budget including retained generations, and independent EOP ownership of descriptors, snapshot and HUD destination. The local guide set selects the destination. Rotating into a held set or assuming source and destination dimensions agree is unsafe.

### Dedicated capture and test plan

1. Obtain separate authorization after the active session. Use an isolated capture build with the same three blocked features off. Record title/version, original SHA-256, loaded bytes and patched shader identities, backend, render and allocation generations, physical/logical/FG extents, actual swapchain format, color space and HDR state. Begin with capture only. Record SDR controls and confirmed HDR10 separately for game TAA, Helix table composite and mode 5. Treat other executables as separate experiments.
2. Trace the first UI blend, final display transform and presentation for the same parent. Save lossless raw data immediately before and after each draw, the pre-present surface, real, HUD-less and generated frames. Record PM4 offsets, shader bytes/hashes, CB targets, pitch, tile and swizzle, channel order, metadata, mip/view, mask, blend, MSAA, PS/CS user data, exact tables, samplers, constants and barriers. Prove the same scene descriptor reaches the display pass. Do not assume upstream offsets or draw order.
3. Include static flat regions, subtitles, minimap, prompts, fine wires, pans, cuts, focus entry/exit, vehicle transitions, pause and loading. Compare matched UI-visible and UI-hidden frames. Only after identifying the chain, test a private replay with a zero 32×32 RGBA16F UI input and unchanged noise, sampler and constants. Compare with snapshot-only and unmodified controls. Inspect residuals inside/outside UI masks, 64-pixel periodicity, text-edge contrast, exposure and trails. Use a matched real downsample/upsample control for every reduced FG extent. Identical images with visible UI or systematic non-UI dither differences fail the check.
4. Before integration, add host fixtures for malformed hashes, variant and descriptor changes, RGBA8 versus packed 10-bit PQ, tile/view, metadata/fast clear, MSAA, predication, masks, blending, invalid tables, unregistered targets, pitch/overflow, reduced outputs and duplicate producers. Check copy, empty-UI blend, PQ replay, visibility barriers, PS/CS and CB restoration, original draw and last writer EOP in order. Never publish on a missing stage, mismatched parent, stale descriptor or changed generation. Reset history and show the real frame. Repeat shader regeneration, both build modes, the live matrix, memory and pacing gates before any opt-in.

## Offline verification

The isolated Linux build used copies of cached third-party dependencies and FFmpeg, disconnected CMake, Clang, Ninja and serial jobs. Release checks used `-O1 -g0 -DNDEBUG` to bound memory. All three changed production translation units (`nativePm4.cpp`, `nativeShadow.cpp`, `nativeUpscaler.cpp`) compiled from the emulator compile commands with the native upscaler define present and absent. The disabled objects used the same include environment. Existing compiler warnings include deprecated library interfaces and indentation in legacy HUD replay. No full emulator link, package installation or deployment was attempted.

| Check | Result |
| --- | --- |
| Focused CTest | 10/10 passed. Includes both real PM4 translation targets and the live/FG, completion, guest lifetime, VRR and render scale fixtures below. |
| PM4 differential tests | 1,200 calls including 277 refusals matched with fast off/on. The full suite passed again with the label environment flag enabled. Dedicated fixtures check 32/64-bit waits, bounds, skipped or conditional waits, overwritten labels, changing writability, inline repair, tracker offsets and truncation. |
| Synthetic PM4 comparison | 65 calls including 15 refusals matched with fast off/on for each label setting. This is a consistency check. It establishes neither feature engagement on a title nor a speedup. |
| HLX fixtures including `d513e01d5` | Synthetic helper boundaries in the real translator exercise both Done outcomes, restored descriptors, early writes, unpack and inspection on graphics and compute. Host models exercise cold variant recognition, invalid jobs, stale generations, slot wrap, stalled/canceled and out-of-order uses, missing peer confirmation and partial unmap/free failures. |
| ASan and UBSan | Six standalone host fixtures passed for completion, guest submission lifetime, live resize, PSSR live, FG quality and PSSR bridge. |
| Other host checks | Four PSSR edge tests, memory budget shrink and ten render-reference inputs passed. A scratch regeneration matched `upscalerShaders.h` byte for byte. |
| Packaging | Bash syntax and ten selector tests passed, including 12/16 CPU fixtures, hostile inherited flags and mismatched profiles. A disposable framework-dependent .NET launcher build and a temporary entry point for `RuntimeTuningVerification` passed 31 checks with fake games, stub binaries and selector dry-run. No emulator launched. |

For a configured Linux test tree with `BUILD_TESTING=ON`, the focused test set can be reproduced with the following commands. Use an isolated directory for `B`.

```bash
export KYTY_PRESENT_DIRECT_DETILE=0 KYTY_AMM_WINMAP=0 KYTY_DMEM_WINMAP=0
cmake --build "$B" -j1 --target native_gpu_pm4_translator_tests native_gpu_hlx_packet_tests \
  native_gpu_completion_tests guest_gpu_submission_lifetime_tests native_gpu_live_resize_guard_tests \
  native_pssr_live_tests native_fg_quality_tests native_gpu_pssr_bridge_tests video_out_vrr_tests gta_render_scale_tests
ctest --test-dir "$B" -j1 --output-on-failure -R '^(native_gpu_pm4_translator|native_gpu_hlx_packet|native_gpu_completion|guest_gpu_submission_lifetime|native_gpu_live_resize_guard|native_pssr_live|native_fg_quality|native_gpu_pssr_bridge|video_out_vrr|gta_render_scale)$'
KYTY_NATIVE_GPU_LABEL_AHEAD=1 "$B/native_gpu_pm4_translator_tests"
cmake --build "$B" -j1 --target native_gpu_pm4_translate_bench
for ahead in 0 1; do
  KYTY_NATIVE_GPU_LABEL_AHEAD=$ahead "$B/native_gpu_pm4_translate_bench" 2 --fast 0 --compare --acbs 3 --refuse 3 --one-draw 10
done
bash -n beta/packaging/selector-relocated.sh
python3 beta/packaging/test_helix_image_selector.py
python3 tests/NativePssrEdgeTests.py
```

These fixtures cannot prove GPU cache visibility, actual queue scheduling, peer shutdown, driver unmapping, on-screen quality or recovery under pressure. No fault injection into a running process, watchdog/exit stress, real missing-helper launch, live resolution switch, HDR capture or gameplay benchmark was performed.
