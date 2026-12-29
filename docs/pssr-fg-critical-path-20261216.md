# BC250 mode 5 with Helix DLSS and fixed FSR3 2x

Base `ce1a45da5`. **No new gameplay measurement or GPU correctness result.** The same-build TAA advantage on difficult routes is the operator's observation. The [earlier audit](astra-critical-path-20261216.md) reports FG-on worker round trip 5.802 ms and helper GPU 3.266 ms. The 2.536 ms difference includes IPC, scheduling, fence and reply time, with potentially repeated GPU samples. Pack/unpack are outside it. The reported roughly 0.27 ms tracker improvement was FG-off. Neither observation estimates these switches.

## What differs in the code

| Point | GTA TAA table composite | Live PSSR mode 5 |
|---|---|---|
| Inputs | `nativeUpscaler.cpp::TakeBoundaryLocked` copies depth/motion and optional history mask at the TAA read before reuse. An exact early ID, import generation and writer protect adoption by `TakeComposite`. Post processing can run at render size before final reconstruction. | `libPsml.cpp` writes the mfsr2 request and dispatch serial. `PssrPacket` checks gfx, unconditional execution, barrier and v2 contract. `TryPssrHlx` matches camera planes and jitter and builds history for this source and context generation. |
| Helper | Translate-time PREP. With negotiated support, `NoteBoundary` → `BoundariesSubmittedLocked` → `BoundarySubmitted` → worker sends the prepared ID with a sync file. Otherwise GO at pack completion. | Translate-time PREP already runs once. Layout pad is zero and `EarlyStartWanted` excludes this session. Pack EOP authorizes GO. Only worker-validated Done can select the network output. |
| Release | Despite selector early-release=1, `EarlyRelease` rejects stage 5. The generic Submitted → output dma-buf fence → gfx in-fence shortcut is unavailable here. Success selects a private composite table and conditional SDR HUD-less copy. Failure keeps the title draw input. `HlxUse` follows the last sample. | Host gate, success/failure flags, store fence, wake, conditional 4K alpha-zero unpack or current-colour spatial upscale, visibility barrier, exact output EOP. The title still post-processes at 4K. A later scene blit yields the pre-UI image. |
| Guides | Fused when compatible. Early and composite reservations cover different GPU lifetimes. | `FgEmit` requires a matched live camera here. `CanShareGuides` permits factor 1, same render extents, device Z and formats 22/29. `hlx_fg_guides.s` writes both consumers and the pack loop skips both extra copies. Reduced guides still need full-size Helix inputs. |

**Earlier producer audit.** No pre-packet event proves the final contents of colour, motion, depth or exposure. The scene CS hash `9de67a7435960e6a` supplies projection constants during translation. It proves neither GPU completion nor absence of later writes or aliasing. Colour repair also reads depth, the reversible bridge reads exposure, and KHL2 requires validation of a replicated scalar after EOP. A prior frame's addresses or a CPU dispatch serial cannot substitute. The two synthetic mask clears already run only on extent changes. Keep the existing single PREP and pack.

**Fence and traffic limits.** A stream head fence can cover the job whose continuation needs the helper. Waiting on it can create a cycle. Forcing a fresh CS would need independent proof of producer-only completion and cost. The D3D12 source's failed-import fallback in `execute_and_reply` discards the poll result. Existing binaries cannot be assumed to check it. Neither option sends a PSSR fence or releases on Submitted. No helper build or change.

The inverse bridge restores the title's 3840×2160 FP16 target even for SDR display. Verification checks the exact 60×34 consumer and second texture descriptor. Substituting 1440p or directly sampling the helper image changes the title contract. A tightly packed RGBA16F surface is 63.28 MiB each way, a logical size only. The accepted SDR blit uses the title's tone map and dither, then optional SDR edge AA, before UI. `FgInit` and `EmitHudless` already bilinearly sample that display directly to 2560×1440 RGBA8 (14.06 MiB payload versus 31.64 MiB at 4K). `frameGen.cpp` copies a matching plane directly to the working image. Full-size diagnostic captures are separate. The 8-bit layout checks do not prove HDR equivalence. Preserve full real display, UI comparison, all format guards and fallback paths.

## Two independent opt-ins

1. `65a5e73ee` — `KYTY_PSSR_MERGE_EOP=1`. In `nativePm4.cpp::emit_upscaler_boundary`, the pack point's flush and the immediately following `split_at_wait → close_segment` emitted identical tracker stores. For a gated gfx PSSR dispatch with exact retirement ID, no other queued point, pending IRQ or outstanding DMA, let the segment end emit both points. `tracker_point` sets segment effects. `nativeShadow.cpp` patches one sequence per distinct dword and runs both callbacks in ring order, with completion attached to the last entry. The full GL2 release/wait, PFP synchronization, CPU split, resume barrier and independent output and HUD EOPs stay. No stream policy or job count change. First translation logs `shared pack and segment EOP`. A translation hit alone cannot prove execution.
2. `2bbf7c092` — `KYTY_PSSR_FG_TRACKER_GO=1`. Separate from the original FG-off `KYTY_PSSR_TRACKER_GO`. Only live DLSS 1920×1080 → 3840×2160, fixed FG 1440, strict HUD-less pairing. The possible overlap is worker wake and setup after reached pack EOP. Helper GPU work, later title work and the Done dependency remain. First successful reply logs `FG tracker GO matched Done`.

### Why the second option can lend the send

* The worker retrieves the snapshot under the same producer mutex that publishes its proof and reader, even though the PREP hint was queued earlier. Under a nonblocking guide lock it matches full ID, reader, proof, guide index and frame sequence. It rejects conflicting writers, missing camera, calibration, stage capture and sampled proof. Only a successful, non-reset KHL1 PREP with no scalar, capture, compute ring, trace or verification may arm the empty queue.
* State 1 is reserved. Recycling needs 2, presenter acquisition needs 2, and retirement refuses 1, 3 or pending writers. Live PSSR skips worker-side guide completion. Consequently the matched frame cannot be repurposed between PREP and pack EOP. The tracker checks generation, state 1, ready allocation, native and presenter heights, health, pause, quarantine, reset and exact backend/socket/ID. It tries the live mutex before the queue mutex, in transaction order, through the send. Any pending change or contention takes the worker route.
* Any queue pop revokes the offer. An unreached point cannot send. Nonblocking SEQPACKET failure leaves the worker's PREP intact. A successful send and the queued `sent_go` are serialized together. A subsequent switch cannot cancel the accepted request. The worker reuses the saved parameters without rebuilding, consuming another reset or sending again. It alone receives replies. Inflight gated work and exact readers block helper teardown.
* Done size, magic, ID and zero status remain mandatory. Failure takes the spatial branch and resets history. Only `OutputComplete` checks unpack success or sampled RGB to complete the live guides. An abandoned output retains the reader. A HUD writer may be absent at pack time because its draw is later. `PssrHudlessComplete` independently clears only the reached writer. `FgTake` still requires a matching flip, sequence, HUD ID and no pending writer. GO grants none of these rights.

## Local verification and incremental build

CPU-only results in this clone under `build/fg/` (ignored). The real translator with a synthetic PSSR boundary passed slow and fast translation, both switch states, and pending DMA. It produced four versus three tracker RELEASE_MEM packets on eligible input, one fewer eight-dword command before padding. Both retained two segments and the same conditional writes. DMA retained four stores and its idle packet. Existing TAA cases passed. GO assertions and ASan/UBSan passed. Live 70 checks, bridge 191, quality 157, resize/lifetime 1191, selector dry runs 5 + 10 passed.

Supplementary local `tracker.cpp` directly exercises `GpuComplete` with a wrapped send and seeded offers. Twenty cases passed including queue contention, a busy live lock, switch before/after, reset, failed send, changed generation and unreached EOP. The gate, reader, guide state and HUD writer stayed unchanged. This harness and syntax check used declaration-only JSON types for unrelated code, discarded at link. No real helper, socket saturation, GPU or full emulator validation. The clone lacks initialized submodules, including nlohmann JSON. Header download approval failed. No GPU nodes were visible. Keep the existing licensed helper binaries.

The normal Git index was read-only and approval failed. Source files already include the changes. Local history is in `build/fg/series.git` on `pssr-fg`. The bundle `build/fg/pssr-fg.bundle` and numbered patches under `build/fg/patches/` are alternatives for a clean checkout at the base. Do not apply twice.

```bash
git bundle verify build/fg/pssr-fg.bundle
git --git-dir=build/fg/series.git --work-tree="$PWD" log --oneline ce1a45da5..pssr-fg
# Standalone CPU checks from this source tree
mkdir -p build/fg
g++ -std=c++23 -O1 -UNDEBUG -Isrc tests/PssrGoTests.cpp -o build/fg/go
build/fg/go
g++ -std=c++23 -O1 -UNDEBUG -Isrc -DKYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER=1 \
  tests/NativeGpuHlxPacketTests.cpp src/graphics/native_gpu/nativePm4.cpp -o build/fg/packets
build/fg/packets && build/fg/packets --merge
python3 beta/packaging/test_pacing_selector.py
python3 beta/packaging/test_helix_image_selector.py
```

On the operator's isolated build host, reuse a matching, dependency-complete Astra Ninja build configured against this source. Preserve existing compiler, CPU, linker and O3 settings. Use a private test copy of the selector source and ELF only. Check both helper hashes before and after. No install or packaging step.

```bash
B="$PWD/build/astra"  # set to the existing isolated build directory
grep -E '^(KYTY_NATIVE_UPSCALER|BUILD_TESTING|CMAKE_HOME_DIRECTORY):' "$B/CMakeCache.txt"
# If needed, enable tests and native upscaling in that same cache
cmake -S . -B "$B" -DKYTY_NATIVE_UPSCALER=ON -DBUILD_TESTING=ON
cmake --build "$B" --parallel 1 --target kyty_emulator PssrGoTests native_gpu_hlx_packet_tests \
  native_pssr_live_tests native_gpu_pssr_bridge_tests native_fg_quality_tests native_gpu_live_resize_guard_tests
ctest --test-dir "$B" --output-on-failure -R '^(PssrGo|native_gpu_(hlx_packet|pssr_merge_eop|pssr_bridge|live_resize_guard)|native_pssr_live|native_fg_quality)$'
```

Only `nativePm4.cpp` and `nativeUpscaler.cpp` are changed emulator translation units. For an existing object-based incremental link, replay both original compile commands with this tree's source/include paths and private object destinations. Replace only those objects in the matching base link, retaining generated headers, dependencies and flags. No helper SDK required for that relink.

## Paired demanding-route check

1. Use the same candidate ELF with both options unset for A. B enables only FG tracker GO. C enables only merged EOP. Keep the old tracker switch off. Compare A/B then B/A, add A/B if promising. Repeat independently for C before testing combinations. A same-build TAA pair can quantify the route gap separately. Never change live settings inside a timing window.
2. Match the user's troublesome drive, same isolated starting snapshot, cache warmup, weather, traffic as closely as possible, camera, inputs, checkpoint progress, output, HDR state, refresh and pacing. Use a fixed 45–60 s section after warmup and record its flip-relative start per run. Retain the slow frames. Record mismatched, interrupted, faulted and unexercised trials separately. Stop on corruption, lost guides, hangs, memory pressure or helper failure.
3. For low overhead use `KYTY_FRAME_TIMES=<private absolute CSV>` and normal logs. Verify effective selector values, mode 5, D3D12 DLSS Model E, KHL1, live `action=commit target=dlss/1080/fg1/1440p`, verified frames, pairs, rollback=0, sustained generated and real cadence where logged, and the relevant hit line. Check 4K display, HUD edges, motion, disocclusion and cuts. Quiet play suppresses cadence logs. Verify pairing separately if missing. A capability flag alone proves nothing.
4. Calculate each run's real title-flip metrics using the snippet below. Compare within-pair changes, medians and range across pairs. Report sample counts, worst intervals and generated cadence separately. A short 0.1% tail may be a single frame. Require repeatable p99 and low-FPS improvement without loss of output, FG cadence or correctness.
5. For a separate short matched diagnostic pair use `KYTY_NATIVE_UPSCALER_STALL=1`, `KYTY_NATIVE_UPSCALER_LOG=<absolute JSONL>`, `KYTY_FRAMEGEN_TIMING=1`. Confirm final process environment. Keep `KYTY_PSSR_TRACE` and stage capture off for GO. Within the matched ID range report valid `pssr_cost` count (cap 3600), prepared and tracker fractions, p50/p95/p99 of pack, gate, unpack, their per-ID sum, queue and done. Compare all eligible-route frames including misses. Only use nonnegative nested pre/job/post with coverage. Queue and done overlap the GPU gate. Tracker round trip starts at EOP observation. FG's 120-sample breakdown covers copy/downsample, motion check, prep, flow, interpolation and upscale. Native HUD-less and title post passes are outside the PSSR stamps.
6. If needed, run a separate short [P0 trace](../tools/critical-path/README.md) with full GPU sampling and FG timing on both arms. Use `analyze.py` for translation, publish, held pieces, calibrated gfx gaps, tracker delay and guest thread CPU/waits. Use `latency.py` to join real presents by boundary to FG GPU time, generated parent, and PSSR cost ID. Report missing joins. Do not equate elapsed spans or GPU busy with shader time. Alternatively use flip stats plus flip trace 1 for stalls, submit, context switches and faults, and a separate GPU trace for gfx/ACB work and waits. Keep diagnostic overhead out of the primary comparison. Use the isolated runner's final environment when the selector strips trace options.
7. Keep the user's settings fixed. Exercise switching, reset, drain and recovery with the CPU transaction tests separately. Full PSSR trace can check RGB, consumer and HUD pairing on the worker route. It deliberately suppresses tracker GO. Check actual GO hits with the lighter diagnostics and review any failed Done or fallback separately.

```bash
# Example window only. Set lo and hi from the route markers for each file.
python3 - frames.csv 45 105 <<'PY'
import csv, math, statistics, sys
lo, hi = map(float, sys.argv[2:])
with open(sys.argv[1]) as f:
    rows = [(float(r['flip_t_s']), float(r['interval_ms'])) for r in csv.DictReader(f)]
assert rows and rows[0][0] <= lo < hi <= rows[-1][0]
ms = sorted(x for t, x in rows if lo <= t < hi)
n = len(ms)
assert n and all(math.isfinite(x) and x > 0 for x in ms)
print('n, real fps', n, 1000/statistics.mean(ms))
print('p50 p95 p99 max ms', *(ms[(n-1)*p//100] for p in (50,95,99,100)))
for d in (100,1000):
    k = max(1,n//d)
    print(100/d, '% low fps', 1000/statistics.mean(ms[-k:]), 'frames', k)
for m in (37,50):
    print('over', m, 'ms %', 100*sum(x > m for x in ms)/n)
PY
```
