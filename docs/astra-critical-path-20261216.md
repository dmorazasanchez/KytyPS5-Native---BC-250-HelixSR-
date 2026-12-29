# Astra critical path on BC250, 16 December 2026

**No new gameplay savings measured.** The isolated emulator built. All four new GPU switches remain opt-in. Avoid promoting any combination based on this audit. The biggest advertised gap comes from an FG-on recording. The two available FG-off core windows favor postmerge on the tail, but neither establishes a regression or recovery relative to 0.1.6.

## Scope and evidence

The base is `8f60384d556d3991ade7b769c9b365eb03a26582`. The candidate through tests is `58d012704e779deae24ab0233ead45d80f6a1783`. Rejected native FG `f9e9740d4` is outside the ancestry. SDK FSR3, the image pipeline, resolution choices, live controls, trainers and save code are unchanged. No installation, publishing, kernel edits, onejob test, system tuning or user-save access was required. The copied runner disables trainer commands only in the comparison.

I reconciled [the Dec 15 audit](upstream-audit-20261215.md), [presentation tests](etisare-mastag-present-20261213.md) and [PSSR tests](helix-pssr-native-20261214.md) with the actual base. Its older recommendation to force off AMM windows and direct detile belonged to another comparison. Here the reference runs use both. Local `audit-dec16/mastag` at `3f140a0df` has 891 commits outside the base and `audit-dec16/etisare` at `75de886df` has 899. They share 887. The union is 903 distinct commit IDs, with 4 and 12 unique respectively. `superkeka/main` at `3c09c3f1e` adds zero. Corresponding cherry-picks below represent one change when assessing performance.

The sandbox hid `/dev/dri` and `/dev/kfd`. The host listing showed renderD128. The capability-only VM probe could not open it here and the guarded control stopped before game launch. Host requests for the probe, the control, the socket test and linked-worktree Git writes returned `Rejected("approval request failed")` without further detail. Thus zero new pairs, no candidate hardware correctness proof, no new GPU idle, frame time, fault, traffic or visual results. No game was active at the initial check. No attempt to change device access.

## Real flip evidence

Runs under `$R` below are `pssr-vice-core-premerge-20261216-111445` and `pssr-vice-core-postmerge-20261216-111638`. Matched 45 ≤ flip_t_s < 71.2, 1920×1080 DLSS Performance on PSSR to 3840×2160, same save and settings, VRR reported at 60 Hz. The launcher reports native FG off. The actual live commits at IDs 105 and 73 say `dlss/1080/fg0/0p`, zero live FG height and pairs, verified 3, rollback 0. Capability flags such as PSSR_FRAMEGEN=1 are insufficient evidence of activation. The selector removed the JSON log. No preserved dispatch trace proves the helper API in these particular windows.

| Historical window | n | FPS | p50 ms | p95 ms | p99 ms | max ms | 1% low | 0.1% low | >37 ms | >50 ms |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Premerge | 783 | 29.881 | 33.348 | 37.201 | 39.569 | 42.317 | 24.529 | 23.631 | 6.00% | 0 |
| Postmerge | 784 | 29.921 | 33.416 | 35.297 | 36.399 | 39.735 | 26.186 | 25.167 | 0.89% | 0 |

Sorted index floor((n−1)p), FPS from reciprocal mean interval, low FPS from reciprocal mean of the slowest max(1, floor(n×fraction)) intervals. Seven frames determine 1%, just one determines 0.1%. Observed p99 fell 3.170 ms and 1% low rose 1.657 FPS in this single uncontrolled pair. No deterministic input, no matched dense driving, near a 30 FPS cap. The postmerge emulator predates the multi-buffer change. Neither window used this candidate.

| Whole-run watch | Min available MiB | Max GTT MiB | Max full PSI avg10 | Median GPU busy last 25 s | Stop to idle |
|---|---:|---:|---:|---:|---:|
| Pre | 2248 | 10967 | 0.36 | 100% | 22 ms |
| Post | 2440 | 10925 | 0.74 | 100% | 18 ms |

No GPU fault identified in the two game logs. No complete kernel journal or per-queue breakdown was retained. Busy samples cannot distinguish useful GPU work, dependencies and scheduling stalls. Shutdown latency is a separate measurement.

The archived `32330f20a` source and private 0.1.6 binary used the TAA route with early guides/start/release available and selected. Mode 5 here delivers all three at zero. No equivalent TAA gameplay pair was found. To isolate a version effect requires matched TAA on both with the same helper, switches, render, output and route, followed separately by a within-version TAA/PSSR comparison. No numerical 0.1.6 delta is inferred.

## What the helper gap contains

`$R/dec16-perf-baseline-20261216-102847` has **FSR 3 (2x) enabled**, live ID 239, 1440p FG, three pairs, six verified. JSON records DLSS Model E KHL1 flags 0x48. The helper log `data/upscalers/logs/hlx_server-7081.log` confirms D3D12, successful dx12 dispatches and prerecorded jobs. The one-frame startup at ID 102 took 1039.424 ms. Excluding startup, five complete 300-frame windows ending at 402 to 1602 give **5.802 ms worker round trip, 3.266 ms reported helper GPU total, difference 2.536 ms**. Window round trips range from 5.027 to 6.104 ms. The GPU field can reuse a previous sample. Round trip includes dispatch IPC, queue scheduling, device execution, fence and reply. The worker starts its legacy timer after wake and setup. This difference is neither pure CPU time nor a saving. Pack and unpack are outside it.

Two older FG-off captures under `$D` allow finer attribution before `589c781c0` PSSR PREP. Join by exact ID ≥300 with matching source, successful temporal Done, reached output and title consumer EOP, render/output and DLSS backend. All joined jobs had prepared=0. Means in milliseconds are below. The gates include the round trip in these traces. Subtracting elapsed intervals gives residuals, not an attribution to a thread.

| Dec 14 trace | n | pack | gate | unpack | whole boundary | round trip | GPU | RT less GPU | gate less RT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| pssr-dlss-d3d12-20261214-101654, 0x49 | 1387 | .210 | 5.531 | .412 | 6.153 | 4.642 | 3.347 | 1.295 | .889 |
| pssr-vice-claude-cbtm-noon-20261214-185821, 0x48 | 682 | .233 | 5.990 | .433 | 6.656 | 4.982 | 3.524 | 1.458 | 1.008 |

Only the disjoint pack, gate and unpack intervals form the boundary. Whole-boundary p95 was 7.528 and 8.366 ms respectively. These different scenes, flags and earlier helper paths cannot estimate today's overlap. Historical native Vulkan GPU median 4.329 ms vs D3D12 3.338 ms gives no reason to switch.

### Safe overlap and ownership

* `nativeUpscaler.cpp` already queues one PREP from translation via HlxPrerecordWanted. This records the exact parameters in parallel with prior scene work. The PSSR packet supplies that frame's resources, jitter, resets, camera and exposure. No earlier producer proof for the complete guide set was found. The existing HDR and tone-map bridge, motion, KHL1, KHL2 scalar validation and temporal fallback stay in place.
* `nativePm4.cpp::emit_upscaler_boundary` drains producers, emits pack, flushes and writes back GL2 before the pack tracker point, then splits at a CPU-held gate. `f1f28b76c` and `132329211` add `KYTY_PSSR_TRACKER_GO=1`. The tracker can send one nonblocking SEQPACKET GO **at reached pack EOP**, overlapping worker wake and setup. This cannot overlap the helper's GPU read with an unfinished pack. Only an idle work queue with an exact armed ID/socket, healthy DLSS, gfx, FG off, no bound scalar, no capture or verification sampling qualifies. A pop revokes the offer. Mismatch or backpressure leaves the normal worker path. A successful send pins the prepared request through the reply even across a live switch. The worker is the sole reader. No second GO or second reset consumption.
* Matching Done ID, magic, size and status still govern Release. Success/failure flags and the existing store fence precede gate wake. Failure selects current-frame spatial fallback. OutputComplete retires only the exact reader after unpack EOP, with pending readers/inflight blocking retirement. Lost completion leaves ownership quarantined. During verification or full tracing ObservePssrPass checks the title consumer hash `d4ef2e03d45f2260`, 60 groups and the matching surface, with RGB and consumer completion evidence. Routine steady frames do not repeat the full proof.
* Early TAA fence handoff would need an independent producer fence. An open job containing the gate can form a cycle. The local D3D12 fallback at `beta/hlx-helper/hlx_d3d12_fallback.cpp:602` also ignores the poll result after native wait import fails. Submitted alone cannot certify success or authorize unpack. Leave both early fence start and release disabled for PSSR.
* With `KYTY_NATIVE_UPSCALER_STALL=1` and a JSON log, up to 3600 valid `pssr_cost` records join the exact successful worker ID to reached output. GPU stamps at nominal 100 MHz bracket pack, gate and unpack. Only strictly nested helper stamps yield pre/job/post, otherwise −1. CPU queue_ms measures tracker observation under the work mutex to worker timer start including setup. done_ms covers that observation through validated reply. Round trip starts before tracker send when dispatched there. prepared and tracker mark actual hits. Compare gate distributions, queue overlap and hit rate separately. Never add CPU intervals to GPU spans. Full PSSR_TRACE excludes tracker GO. Extra stamps, flip locks, trace sampling and logging have overhead.

`8368e972c` contains source changes to Vulkan host queue submission and dummy mask barriers, plus D3D12 query gating, duplicate timestamp removal, RT/camera parity and fence timeout. No deployment proof. The dual build `bash beta/hlx-helper/build.sh` stopped at exit 2 because `beta/hlx-helper/deps/nvngx_dlss_sdk/nvsdk_ngx.h` is absent and requires separate vendor licensing. wineg++ exists. No download, substitution or FSR-only rebuild. Staged KHL1/KHL2 helper hashes match the archived copies.

## Stream, mapping and presentation

Upstream `167b29fc3` observed about 49 job endings on slow driving frames versus 3 at 30 FPS, a count without a per-job time. Relevant follow-ups include `5b36005b1` / local `2c15086ca` for preambles and empty flushes, `fc38c7709` / `168e02107` for ListedHandlesGen, and `f24b36729` / `9b1cc1347` for unsupported ioctl latching. The archived launcher exported the three values 1, 1, 2 with no base readers. The isolated control explicitly zeros all three. New consumers read once at startup. No automatic stream defaults in the candidate source, including removal of stale exports in PPSA01547 and PPSA29660 (`a724eefc2`). Do not pair this ELF with the unmodified archived selector.

| Switch under KYTY_NATIVE_GPU_ | Implementation and evidence required | Fallback |
|---|---|---|
| STREAM_REHEAD=1 | `2107ee4e6`, nativeShadow.cpp ReheadLocked after a synchronous break or slot miss. Only a nonempty nonfinal batch with CP shadow load and no hold, stop or boundary. First rehead sequence logs success. | End old chain, preserve batch metadata and restore Front(false,false) through fresh CS, BO list, fences and VA bookkeeping. No restart from blocking wait callbacks. Trampoline ownership timeout triggers existing failure stop. |
| STREAM_SLOT_RELEASE=1 | `7b230ae7c`, nativeSubmit.h WriteStreamIb under pressure. Same gfx ring and head sequence and strictly 0 < recorded chunk < PFP done < pending. First actual reuse logs. | The marker is at chunk entry. Equality, wrap ambiguity or another head cannot prove consumption. Only IB bytes are reusable. Ordinary submissions clear tags. Head fences and resource ownership remain intact. Otherwise poll completed slots or end the chain. |
| STREAM_LIVE_FLUSH=1 or 2 | `7a4699d34`, nativeShadow.cpp StreamFlushLocked and GemBacking::LiveVmFlush. Mode 1 can continue after a changed mapping. Mode 2 also tries before a new head after new issues. Logs pre, continued, missed, rc and flags. | Require no new listed BO, no pending in-fence, no deferred dependency beyond the head, no closing, age or hold, and a stable snapshot across the 2 ms ioctl. Require success, nonzero GFX mask and credit. Refusal, timeout, race or unavailable ABI retains fresh CS. Preflush never replaces submission. |

VaIssued advances after successful GEM_VA, VA2, GPU WinMap batch and KFD map/unmap calls. It is an issue serial, not proof of completion. External range clears mark stale again after changes. Keep STREAM_VM_RENEW=1. The existing StreamContActive preamble check, empty closing markers and independent KFD synchronization remain. `3d12b3210` reported dense-city frames over 37 ms rising from 11% to 24% with slicing. Slice and yield settings remain zero in the bench.

**Read-only host evidence.** Kernel `7.3.9-1.509-cachyos-bc250`, sched_ext lavd 1.1.5, highest advertised SCLK 2230 MHz (idle sample at 500, no lock inferred). Module parameters bc250_vm_flush=2, bc250_winmap=1, bc250_winmap_onejob=0. Flush and WinMap job stats sampled as 0,0,0,0. The installed kernel build header `include/uapi/drm/amdgpu_drm.h` defines VM op 0xbc25, probe bit 2, timeout shift 16, returned GFX bits 15–0, credit 62 and waited 63, WinMap v1. Kernel configuration and header alone cannot prove flush credit on a live queue. No direct ioctl result here. GEM_VA2 requested in the old environment but logged unavailable with both ABI fields −1. Actual defer 0, explicit 1, timeline 1, presplit exact 1.

* **AMM WinMap active** via gemWinMap.h WinMapMode and gemBacking.h. Local `81fcc1003`, upstream `0e9088386` and `215e39150`. Both core logs confirm eight CPU and GPU windows, version 1, max 4096 ops and 12288 MiB pinned, DMEM off. Upstream reported roughly 360 → 150 ms of mapping per second and 0.72 → 0.28 frames over 50 ms per second, n=1. The commit labels its driving order “on vs off” while the standing pair is off vs on. Treat direction cautiously. Neither number is a new saving. The v3 standing allocate-prt 119.8 → 74.4 µs is per allocation. A sysfs parameter and v1 query cannot certify that specific implementation. onejob stayed off.
* **Typed-base already enabled** by nativeShadow.cpp SetTypedBaseElision unless zero, delivered 1. Upstream `69fdbb0e5` native 1440p TAA spins measured worker 22.73 → 19.92 ms, guest p99 40.22 → 38.81 ms. Different domains and workload. Same commit reports a worse standalone handles-cache drive. CreatedHandles cache remains off (`a364171b0`). **Translate fast off** in nativePm4.cpp TranslateFastDefault and delivered 0. `2354b1701`, `fbca1cbcd`, `5c762a77a` concern translation. Six historical synthetic cold pairs had median DCB 5.479 → 5.477 ms and 18 ACBs 1.494 → 1.443 ms, CPU only.
* **Multi-buffer detile preserved** at `8f60384d5`. The postmerge historical log still took the mirror on its first direct flip. `$R/pssr-vice-multi-detile-20261216-104512` reports in-place 3840×2160 format 37 and 0/3600 mirror copies during FG-on playback. `src/graphics/presentation/window/swapchain.cpp` still calls DetileNativeVideoOut, transitions the frame to transfer destination and calls Image::RecordUpload from linear scratch. Direct storage-image output would require format, layout/barrier, fallback and final-reader parity. No removal or time credit.

## Scheduling and pacing

The `59d33dbad` source title profile contains the five switches of `3d12b3210`. The copied core-regression PPSA38500 profile lacks the env block. Its selector explicitly sets low context priority. No evidence that it forwarded the poller, sync, cursor or anchor. Source selector `b891226cc` validates explicit candidate overrides. The isolated archive-based harness applies a controlled matrix after the strip. All ten dry runs passed 26 final environment checks each. **Dry delivery proves no runtime hits.**

| Variable after KYTY_ | Reader and history | Actual status |
|---|---|---|
| AMPR_CROSS_WAKE | `cc3e83032`, `ce1de335e`, `5086cd165`. Base liveFlags.cpp accepted it, libAmpr.cpp poked unconditionally under a registry mutex. `6a781d15f`, `3a647a88e` give PokeOther a live reader. | Preserve base behavior with default 1. Only a signal is shared. Detach drains locked notification access, then request stop, notify and join. No peer queue lock. Disabled peer waits regain 100 µs polling. Timed waits bound missed notifications. First successful cross-engine delivery logs. No new baseline wake saving. |
| APR_ONE_POLLER | `7e1a8eb18`, CommandEngine::OnePoller reads once locally. | Off in control. First actual single poller entry logs. One timed poller with other sleepers up to 2 ms. |
| SYNC_FASTPATH | `7e1a8eb18`, `79acfc705`, kernel/eventFlag.cpp and semaphore.cpp. | Off in control. `7c6da91a7` logs first successful wait CAS per primitive. |
| NATIVE_GPU_PICK_CURSOR | `a364171b0`, nativeSubmit.h PickSlot. | Off in control. First cursor selection logs independently of handles caching. |
| NATIVE_GPU_CTX_PRIORITY | `736d6adbd`, nativeSubmit.h context creation. | Low confirmed by NativeSubmitter in both historical logs. Kept low in every dry arm. |
| VRR_ANCHOR | `a0bf7127` adapted as `ba660f2a6`, presentation/vrr.h AnchorVblank and videoOut.cpp. | Absent historically. Explicit 0 and 1 forwarded in dry runs. With 1, use due time only below 0.5 ms late. Both modes report every 600 VRR ticks. No candidate playback. |

Upstream VRR measured about 53 µs wake lateness on Astro. GTA at 120 Hz output with 60 ticks, 120 s, one run each, p50 33.48 → 33.32 and p99 40.55 → 36.55 ms. This is pacing evidence on another configuration. Check anchored counts and flip intervals separately from GPU time. VBLANK_LEAD_MS=6 is fixed-rate only. It contributes no measured 6 ms saving here.

## Reproduction and artifacts

The linked worktree's shared Git index was read-only. Source edits remain in this worktree against normal HEAD `8f60384d5`. Atomic commits are on branch `astra` in isolated metadata `$B/series.git` using the existing object store read-only. `$B/astra.bundle` and numbered `$B/patches` carry the series relative to the base. Inspect or import on a clean base, without applying the patches again over these edits.

Run from the assignment root. These local scripts use the existing read-only object layers because this checkout lacks initialized build submodules. Build.py takes the O3 commands from verify/base-compdb.json and Ninja dependencies from native-ps5-helix-fg-20261215/build/o3-baseline/bin, layers merged and multi-detile objects/generated headers, recompiles eight affected translation units serially, and links with one thread into B. It is an incremental local build. The scripts and checksums are in B, outside the source patches.

```bash
U="$HOME/kyty/work/upstream-dec16-20261216"
B="$U/build/astra-critical-path"
R="$HOME/kyty/work/v019-neon-live-20261214/build/live-019/runs"
D="$HOME/kyty/work/pssr-native-selective-20261214/build/native/runs"
git rev-list --count audit-dec16/{mastag,etisare} superkeka/main --not 8f60384d5
git bundle verify "$B/astra.bundle"
git --git-dir="$B/series.git" --work-tree="$PWD" log --oneline 8f60384d5..astra
nice -n 10 python3 "$B/build.py"
nice -n 10 python3 "$B/tests.py"
python3 beta/packaging/test_pacing_selector.py
python3 "$B/stage.py"
python3 "$B/analyze.py" "$R"/pssr-vice-core-{pre,post}merge-* \
  "$R"/dec16-perf-baseline-20261216-102847 \
  "$D"/{pssr-dlss-d3d12-20261214-101654,pssr-vice-claude-cbtm-noon-20261214-185821}
```

All 13 CPU suites passed with assertions enabled, including 70 PSSR live, 191 bridge and 1191 resize checks, completion and held submission lifetime, packet generation, watchdog, WinMap, VRR, mapping synchronization with mode 3, stream policy and pressure, GO and AMPR. Mock DRM exercises refusal, stale generations and tagged storage. It does not execute the command processor. Five selector tests passed. AMPR stress used two concurrent senders and 1000 detach/destroy cycles. ASan/UBSan and TSan passed separately. Leak detection disabled under ptrace. Simulated send failure passed. Optional real SEQPACKET saturation stopped at EPERM on send, unverified. Logs include tests.log, individual *Tests.log, selector-tests.log, sanitizers.log, socket.log, build.log, dry-checks.log and analysis.txt.

```bash
g++ -std=c++20 -O1 -g -pthread -fsanitize=address,undefined -Isrc tests/AmprWakeTests.cpp -o "$B/ampr"
ASAN_OPTIONS=detect_leaks=0 timeout 15 "$B/ampr"
g++ -std=c++20 -O1 -g -pthread -fsanitize=thread -Isrc tests/AmprWakeTests.cpp -o "$B/ampr-tsan"
timeout 15 "$B/ampr-tsan"
"$B/PssrGoTests" --socket
cc -I/usr/include/libdrm "$B/probe.c" -o "$B/probe"
"$B/probe"
```

The staged AppDir is a copy of core-regression with private ELF, selector and replay, no zswap lease or OOM adjustments. The copied runner uses merged/golden-recovery save-snapshot and patches in separate homes under B/runs. No live saves. It requires a 4K screen and visible GPU devices, refuses existing game/helper or KFD activity, checks kernel faults and requires available memory >10000 MiB, GTT <1200 MiB, full PSI avg10 <0.5 and busy <20%. Stop below 1800 MiB available, above 11600 MiB GTT or full PSI 1.5, on detected fault or at the cap. No automatic batch of hardware launches.

```bash
for arm in control go anchor rehead slots flush wakeoff poller sync cursor
do
  python3 "$B/run.py" "$arm" --dry-run > "$B/dry-$arm.log" || break
done
python3 "$B/check-dry.py"
# On an idle GPU-visible host, one guarded trial at a time
python3 "$B/run.py" control --duration 85
python3 "$B/run.py" go --duration 85
python3 "$B/analyze.py" "$B"/runs/astra-*
```

For hardware evaluation, run only after successful preflight. Use the same candidate control and one intervention per trial. Prioritize GO then anchor with AB, BA, AB order, reviewing each before continuing. Proceed to individual stream arms only on verified hardware, require nonzero relevant successful counters including **continued** for a continuation claim. A miss or preflush alone proves no continuation. Control enables existing cross-wake, wakeoff disables it. The isolated replay-pan moves the right stick around 51.5–58.5 s after PadInit. Confirm replay, live commit, D3D12 dispatch, settings, zero generated pairs, exact size, visual correctness and comparable scene progress. A repeated camera input neither fixes world timing nor substitutes for dense driving. No verified dense drive was available. Reject incomplete, mismatched, faulted or unexercised arms. Inspect frames.csv, watch.csv, game.log, helper logs, upscaler-events.jsonl and data/runtime/flips.csv. FLIP_TRACE=1 supplies CPU-side activity and stalls. GPU clock tracing would change IBs and belongs in separate matched diagnostics. Compare both worst frames and paired distributions. Do not promote a tail regression or extrapolate from a capped camera test.

| File | SHA-256 |
|---|---|
| B/kyty_emulator and B/AppDir/emulator/elf/kyty_emulator_gta_vi | `cb04a1ca286aa8ba3c7f8044d57f707ba532a243881f8508b9c50f36f1f6fc2b` |
| B/control-8f60384d5 | `df0446c061894ab06f566224995b8975c75ec415e9c07c0e32c28b26b8c3718a` |
| U/build/core-regression/AppDir/emulator/elf/kyty_emulator_gta_vi | `7255c6f9b78d70bd1e9d7a25b87a9b41b7fd90aba473de29424861aba60b871c` |
| ~/kyty/build/unified-v015-20261212/release-private-0.1.6/AppDir/emulator/elf/kyty_emulator_gta_vi | `e076a74ff596786704e600bb35e001664a6b0b4dc647cefb0298dc2237fbe30f` |
| B/AppDir/upscalers/helper/hlx_server.exe.so | `dc136e30cdad8b4c1dcd0b5e6b71e426e6b252816799a7c0afaceb67875e673f` |
| B/AppDir/upscalers/helper-khl2/hlx_server.exe.so | `5d49af32399cde7aa3745cfe4a2a1016ab8e0c09f7f567af0e3cdc4699c02994` |
