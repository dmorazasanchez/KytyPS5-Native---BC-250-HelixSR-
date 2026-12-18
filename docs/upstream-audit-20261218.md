# BC-250 upstream port audit, 18 December 2026

**Keep the current translator and PSSR path.** The first performance experiment worth isolating is the REWIND wake from `77c6e3d54` and `8bdeda063`. Measure how often the title actually calls that setter. Next investigate contention and mapping costs separately. None of these patches establishes that geometry can run above 24 CUs.

## Scope and evidence

Recovered from Claude session `6757a1a7-2d39-4486-b367-14e6664bec10` (original user request at JSONL line 5, final search on `KYTY_NATIVE_GPU_VA_DEFER`, no completed answer). The assignment was a read-only port assessment, with dependency order and a future GTA VI experiment plan. The sections up to *Port order* are that read-only report. The ports made afterwards, their decisions, tests and blockers are in [Implementation, 18 December](#implementation-18-december). No gameplay, device access, system changes or pushes at any stage. Existing launcher artifacts were left alone.

Compared source at `dev/dec17-fg-stall` **1770e82cc** against the fetched refs below, starting from the [previous integration](upstream-dec16-evening-integration.md). These are reproducible snapshots. Remote activity beyond them is outside the comparison.

| Ref under `refs/upstream-scan/` | Excluded base | Included tip | Reviewed |
|---|---|---|---|
| superkeka/dev | 923743287 | 762501a8c | 12 non-merges |
| etisare/dev | 84e86e32c | 5ffa7aab1 | 73 non-merges |
| mastag/bc250 | e52461738 | 18ff0ebcc | 4 non-merges after excluding Etisare dev |

Reproduce the lists with `git log --reverse --no-merges --oneline BASE..TIP`, adding `--not 5ffa7aab1` for MastaG. Compare `git show HASH -- PATH` and `git show HASH:PATH` to the local implementation, including `git diff 2c9442b76 9c7d5cc10 -- PATH` for the December 17 port. Rewritten histories make ancestry alone misleading. File names below refer to `src/graphics/native_gpu/` unless qualified. The findings describe source behavior. Risks, priorities and performance effects are engineering estimates.

**Reported baseline, not measured here.** PPSA38500 on BC-250 takes 37–38 ms per real frame, ~32 ms gfx GPU time. The brief attributes ~150 µs of syscall time and ~9 TLB shootdowns per AMM map to the workload, and ~3.6 ms/frame of gfx starvation to the translation worker, including ~1.9 ms asleep at ~2.9 invalid REWINDs. These intervals can overlap. A stop-to-valid interval includes time the title still needs to produce commands. Only the delay after validity is directly recoverable by a wake. CPU TLB shootdowns, GPU page-table fence waits and KFD invalidations are different costs.

## Resumed check — which VA switch actually matters?

* `gemBacking.h:493–507,3115–3132,3206–3221` initializes the timeline and probes explicit sync before reading `KYTY_NATIVE_GPU_VA_DEFER`. Only the exact value `1`, a successful legacy GEM_VA explicit-sync flag probe (`m_va_flag10`) and a timeline syncobj enable it. GEM_VA2 alone can produce `explicit=1` with `effective=0`. Use the startup `GemBacking: VA_DEFER requested=… effective=…` line.
* **Scoped coalescing** uses `KYTY_AMM_VA_BATCH` (default on). `DeferVaSync::Flush` waits at the outermost scope. `VaSync::ScopedPoint`, `BindView` and `BindExternal` retain the dependency in `GpuMappingIndex::Range::wait_point`. Splits preserve it and `Ready` checks completion. `src/kernel/memory.cpp:3724–3726` already opens the scope before replacing the reservation. Outside a scope the external path can still call `Finish()` under lock.
* **U1** batches consecutive AMM map records through `AmmBindBatchBegin/End`. In `src/libs/libAmpr.cpp:1602–1628,2300–2490`, `AmmVaBatchOn` excludes U1 from the alternative worker-level scope. Nested mapping scopes can still exist. With effective VA_DEFER, `BindView` bypasses its usual U1 collection branch. Treat these modes as interacting.
* **Submission deferral** moves eligible bind waits to consumers. See `VaSync::Finish`, `DeferVaPoint`, `WaitVaDeferred`, `nativeShadow.cpp` job VA stamps and `StreamFlushLocked`, and `nativeSubmit.h::PrepareKfdSubmission`. A continuation requiring a newer point than its head must break for a synchronized submission. Preserve helper fences, changed handles, invalidation ordering and failure rejection. This protocol does not by itself order APR reads and guest completion events.
* **WinMap** (`gemWinMap.h`, `GemBacking::EnableWindows`) batches patch 0044 CPU/GPU mapping operations. Mode 1 requests both, 2 requests GPU windows only, 0 disables. Check actual CPU windows, ejections and fallback. The ioctl is the mechanism here that can combine CPU page-table changes. Deferring a DRM wait alone cannot remove those syscalls.

For the eligible dmoraza PPSA38500 preset, `beta/packaging/selector-relocated.sh:548–628` selects U1/32, VA batching, WinMap 1 with batching, stream renewal/rehead/slot release/live flush 2, one APR poller, cross-wake and sync fast paths. It also selects tiled import and leaves DCC opt-in. The title JSON by itself omits much of this. The selector sets FAST_RESERVE=1 unless overridden and VA_DEFER=0 at lines 461 and 1050 for the relevant native path. Later runtime resolution can override settings. The dmoraza preset in `runtime-settings.json` is empty, while mastag requests VA_DEFER=1. The regional JSONs for PPSA01547/29660 request 1, which says nothing about PPSA38500. Inspect the final environment and effective log. Lines 1165–1188 force windows and direct detile off and clear imports for `KYTYPS5_UPSTREAM_AUDIT=1` or `KYTY_NATIVE_GPU_LABEL_AHEAD=1`. Such runs cannot serve as the WinMap-on reference.

## Superkeka dev

### 1. `8bdeda063` — direct command buffers · very high risk · defer the rewrite

**What changes.** Across 37 files (+11,566/−5,533), the primary path moves from flattening, translating and copying packets to scanning guest memory. `nativeSafeForms.cpp` classifies packets, tracks state, writes and gates, follows calls/chains and produces a plan. `nativePassthrough.cpp::PassthroughLayout::Lay` and `nativePm4.cpp::Pm4Forwarder::Forward` emit cuts, calls to guest IB2 spans and state needed at boundaries. Waits, interrupts and incompatible forms need special handling. This saves host work on long unchanged spans but adds scan, cache and lifetime obligations. It also introduces recording/replay, replaces translator tests and removes the translation bench and ACB null gate. Retain local regression coverage.

`nativeShadow.cpp:1673–1713,3694–3703,6741–6758,6887–6897,9247–9255` requests direct execution unconditionally on this path. DCBs need GEM, a submitter and CP shadow **load** with context, gfx SH and CS SH. UCONFIG is restored separately. ACBs require asynchronous KFD compute rings, labels and no ACB CU clamp. AGR is refused. Unsupported work reaches `TakeRefusal` and `StopUnsupported`. Disabling CP shadow is no translator fallback. Guest IB cache visibility, KFD queue splitting and exit guards in `nativeSubmit.h` change alongside host EOP interrupt routing/payload and EV_CLEAR handling in `renderer/renderContext.cpp` and `sync.cpp`.

**What is genuinely new for the stall.**

* REWIND handling exists on **both** sides of this commit. Check `8bdeda063^:src/graphics/native_gpu/nativePm4.cpp` and local `FindRewindStop`, plus `LabelPipeline::Work`. Local code already cuts deep chains, holds later graphics jobs, lets compute progress and keeps streams open by default. Local `TranslateComputeAhead` corresponds to `ForwardComputeAhead`, including queue ordering and all-waits-on-GPU gating. There is also a local opt-in ACB thread. Both trees have `SetBeforeBlockingWait`.
* Local `src/libs/agc.cpp:4034` writes the valid bit without notifying the worker. Upstream `77c6e3d54` calls `ShadowRewindSet` for nonzero state. `8bdeda063` publishes/clears `g_rewind_waited`, matches the packet address and calls `WakeForRewind` under the condition-variable protocol. Port these ends together. Keep the validity recheck and timed fallback for direct memory writers and registration races. Check synchronization of the control-word store and acquire loads. A matched notification count alone cannot show time saved.
* `StreamDryLocked` and `kStreamDryOffset` add a PFP progress write before waiting for the next part. The head qualifies immediately. A continuation qualifies when the counter equals the pending part. The scan can then publish at safe IB boundaries when the queue is clear, avoiding needless splits while the CP has work. See `nativeShadow.cpp:5838–5864,7045,9218–9238` and the **tip** version of `docs/native-gpu-streamed-dcbs.md`. Local `TranslateChunks` uses guest boundaries or a dword budget, with optional slices. A dry signal could guide these cuts, but cannot undo time already spent flattening. Test instrumentation first.

**Where local work attaches.**

| Local behavior | Requirement before considering direct execution |
|---|---|
| `nativePm4.cpp:6099–6170,6731–6745` handles libPsml's `IT_NOP` marker `R_PSSR` (0x1B) | Force a planner cut at the marker and call `NativeUpscaler::PssrPacket` with the original guest VA and queue semantics. The CP would skip the NOP and leave output unwritten. Preserve pack, gate, merged EOP, helper waits, output and tracker points. No equivalent handler appears in the rewrite. |
| Draw/dispatch interception, TAA, HLX and FG (`nativePm4.cpp:4905,6059,7929–8070,8170`) | Expose state and source identity at cuts for capture, composite redirect, depth, display writes, HUD-less copy and scene blit. Recreate touched-register restoration, success/fallback and tracker ordering. A span call bypasses per-packet hooks. Keep the translator for affected workloads until parity is proven. |
| Typed bases and geometry | Upstream `nativePm4.cpp:3987` tracks separate draw and dispatch bases and restores both in preambles. Local redundant typed SET_BASE elision applies where packets are synthesized. Re-prove it there. Local `SetGeometryCuMask` filters RSRC3_GS writes. Direct spans can bypass that filter. Require equivalent coverage of writes, tables and restores before enabling any such path. |
| Streams, mapping, exit | Keep `PublishStreamLocked` timeout failure before reuse, `CanRehead` load check, `DecideStreamContFlush`, VA stamps, handle generation, fresh CS on helper fences, P0 tracing and stalled-stop guards. Upstream's trampoline wait can break on timeout and continue toward publication. Reserve scratch fields against the local layout. A dry marker is distinct from a slot-release proof. |
| Title and presentation policy | Leave `beta/title-defaults`, selector, `runtimeLinker.cpp` calls to `GtaPssr::Install` and `BasePssr::Install`, Wolverine gates/watch, Vice Suite shared overlay and display imports intact. Loader policy survives outside the translator, but cannot make the GPU consume a skipped marker. Old chunk flags do not automatically control the new scan. |

**Dependencies and payoff.** `GuestViewAt` uses `6068915c8`'s `GuestViewRange`. Tracker wake filtering calls `a57cce471`'s `HadWaiters`. AGC and SafeForms must agree. Backport individual interfaces or integrate as a separate backend. Potential savings are in worker time and ring bubbles. GPU execution of the title still dominates, and no GE fix or guaranteed 3.6 ms saving follows.

### 2. `6068915c8` — mappings and APR · high risk · split into experiments

* `GpuMappingIndex::LookupDirect` carries a backing offset. `GuestViewRange` can avoid the long GEM lock, with a locked fallback, and `DmabufPieces` caches up to 16 answers by backing range with carve invalidation. Local `ReadGuest` and `DmabufPieces` take `m_lock`, while `TryReadGuest` returns zero on contention. Introduce a separate backing field and adjust the right fragment offset when splitting. **The fourth initializer field locally is a wait point**, so copying upstream aggregate initializers would corrupt readiness. Retain nonblocking translator behavior and invalidate on local carve, replacement and residency transitions.
* `PhysicalMemory::ReserveAutomatic` caches longest free runs inside resident blocks. Local `src/kernel/memory.cpp:1924–1975` already offers `KYTY_AMM_FAST_RESERVE` modes 0 legacy, 2 compare, 1 fast. Exercise this before importing a competing allocator index. APR polling/wake changes overlap local `HandPoll`, one-poller and cross-engine wake logic. Check missed wakes and idle CPU separately.
* `DeferVaSync::Take` transfers the outer point to the mapper's `g_maps_made`. `src/libs/libAmpr.cpp` stamps reads and waits before their writes, address/event publication and submission completion, including error termination. This can overlap SDMA latency with more commands. It supersedes the pending lists from `63a114cdb` and moves the inner mapping scope back below replacement. Local U1 waits at batch end. Upstream `WaitMapsLanded` discards the boolean from `WaitVaUpdates(50, maps)` and the end path can then mark the submission landed. **Do not import that failure behavior.** Retain readiness checks and propagate timeout before publication, access or signaling.
* `KYTY_APR_ALIAS` defaults on upstream only with queue ordering. `AliasRun` and `BeginDeviceWrite/EndDeviceWrite` allow `pread` into a permanent backing alias, avoiding guest first-touch faults. Watched pages fall back and a watch appearing during the write triggers invalidation. Local `libAmpr.cpp:2735` reads into the guest destination with a protected-page fallback. **Build dependency** — `6068915c8` calls `IsWatched` supplied later by `8bdeda063` in host GPU `pageManager.{h,cpp}` and `renderer/renderContext.h`. Extract that small interface first. Verify alias continuity across WinMap pieces, cache invalidation, overlapping unmaps and partial reads. Keep `KYTY_AMM_APR_ORDER=1`.

Expect possible reductions in lock stalls, page faults and visible waits. None of these changes replaces the 0044 CPU window batching path or addresses GE. Port lookup/cache, alias writes and point handoff independently, in that order. Preserve existing PSSR/HLX and display buffer lifetime rules.

### 3. `63a114cdb` — coalescing and KFD signal page · partial overlap

**AMM.** Upstream queues pending direct and external ranges, clips them on erase/replace, unlocks for waits and publishes after completion in `Finish(true)` or `Flush`. This avoids a per-piece wait and stale resurrection. Local per-range points, generation checks and earlier scope placement cover the main intent. The publication models differ outside scoped binds. Skip replacing the index, retain its timeout tests and check external contention separately. Low incremental performance expectation on U1. High regression risk from mixing this with the later point-transfer model.

**KFD.** The patch addresses reported Linux 7.3+ zero-offset CREATE_EVENT failures. `nativeKfd.h::KfdEopEvent::Init` tries a coherent 32 KiB GTT allocation first for both `OpenPatched` and `Stock`, supplies its handle, maps through DRM, shares the page with `KfdEopLog` and falls back to legacy allocation. It reserves `NativeSubmitter::kKfdSignalPageVa` and retains bound backing for the KFD lifetime. Local `nativeShadow.cpp:3715–3758` already retries ENOMEM on the every-ring path using `CreateKfdBuffer`, maps the dma-buf and shares it. **Stock relay remains different** — `m_irq_stock.Stock(fd)` still uses the legacy path. Adapt stock support independently only if needed. Audit address collisions, mmap failures, mailbox arming, partial registration and fd lifetime. Local code deliberately retains possibly registered backing even on failure. Avoid a premature free. Medium/high correctness risk, possible interrupt versus polling benefit on affected systems only. No AMM, REWIND or geometry gain implied.

### 4. `77c6e3d54` — AGC builders and guest CP · high risk · extract the wake only

`src/libs/agc.cpp` changes strict/soft reservation, alignment and grow handling, tracks ACB builders across moves, emits MEC-safe tag stand-ins and compute initiators, and builds versioned guest context/SH/UCONFIG defaults, reset and suspend state. `libAgcDriver.cpp` adds exports including clear state, reset, marker and atomic builders. Guest GPU `pm4Handlers.cpp::CpOpWaitSafe` and `WaitSafeForRendering` distinguish a flip-safe wait by packet form and watermark/EOP order from a real label poll. Reset-table register handling becomes more permissive with a strict diagnostic option.

Local VideoOut already exposes `NextFlipRequestId` and `EopFlipOrder`, with local wait encoding and translator assumptions. Changing builders alone risks misidentified waits, state loss and altered stream boundaries. `nativeSafeForms.h` (including tag helpers), the wake receiver and CMake registration for `AgcHleWordsTests` come with `8bdeda063`. Pair producers and consumers for any later full port. The setter notification is independently adaptable. The rest targets compatibility, with no established AMM or GE benefit.

### 5. `a57cce471` — wake after unlocking · medium/high risk · selective port

`src/kernel/waitSlot.h::WaitWakes` publishes release under lock and defers Linux futex wakes until lock destruction, with 16 inline words and overflow storage. Event flags and semaphores use it for signal, cancellation and deletion paths. `syncOnAddress.cpp::HadWaiters` adds a conservative ever-used bucket bitmap for the later tracker. The pthread diff is commentary. Local `eventFlag.cpp::ReleaseMet` already supports `ReleaseNoWake` on the opt-in Set path. Local `semaphore.cpp::WakeWaiters` and `WakeWaitersFast` still release in place. Preserve `KYTY_SYNC_FASTPATH`, count accounting, waiter order, lifetime and non-futex behavior. Port and stress the wake list separately from the bitmap. Reduced lock convoys might help command producers reach REWIND sooner. This cannot directly wake the translation worker or reduce mapping syscalls.

### 6. `e2e0af0c1` — audio · medium risk · split

Upstream `src/libs/acm.cpp` groups long convolution tails in eights with spectrum history and invalidation. Local `kAcmTailFactor=4` already partitions long filters under `KYTY_ACM_TWO_LEVEL`. Compare output and worst batch latency before replacing it. `ajm/ffmpeg_decoder_common.h` pools opened decoders by configuration for MP3/Opus reuse, and `ajm.cpp` wakes at most one worker per chain instead of broadcasting. These are separate candidates. Test reset state, error reuse and short sounds. `src/common/deviceThread.h::RealtimeFromRtkit` adds a Linux scheduling fallback with process resource-limit implications. Leave that out of the performance port. No GPU dependencies. Possible CPU headroom only, with audio glitches or scheduling interference as regressions.

### 7–12. Independent changes

None of these six removes a measured steady-state GTA VI bottleneck. They do not require the direct backend. Preserve local loader, stream, AMM and presentation changes across all six.

| Commit | Source, local comparison and decision | Risk |
|---|---|---|
| `c7f049d86` | **Already have.** `nativeShadow.cpp::StopGpu` leaves stalled KFD queues to process exit to avoid racing queue destruction and freeing the MQD twice. Unset `KYTY_NATIVE_GPU_STOP_SKIP_KFD` follows watch mode. Preserve normal-stop ordering and the existing watchdog. | Severe if lost, no reason to reapply. |
| `7fac0a291` | **Already have.** `src/common/emulatorConfig.cpp::IsNetworkConnected` handles absent config. `src/libs/network.cpp` restricts offline resolution, socket peers/binds and host information while retaining localhost handling. The network source and `NetResolverTests.cpp` match the commit. Preserve local helper integration. | Low duplicate value, connectivity regression if replaced. |
| `c7769d204` | **Port separately if wanted.** `src/libs/dualSenseHaptics.cpp` limits nonzero wireless motor changes to 100 ms and 16 levels to reduce Bluetooth output pressure, retaining silence handling. Local minimum is 50 ms and left-only speaker mirroring already exists. Keep wired, grip and HD audio paths. | Low, check weaker/late rumble and prompt stop. |
| `475ec5158` | **Split or skip.** `tools/bc250-lodhw/kyty-lodhw.c::ReopenCardIfGone` reopens stale debugfs descriptors after resume. `tools/kytyps5-native/kytyps5-decky.py::call_each` correlates concurrent plugin disables and saves recovery state first. Neither fix is present in that form. `white-bench.sh` switches translate to forward log parsing, inappropriate here. | Medium for helper lifecycle and plugin restoration. No runtime or system action warranted. |
| `b98e724bd` | **Reference only.** `tools/bc250-native-probe/probe.c` adds opcode, VMID/IB2 chain, valid REWIND and generic packet cases. Useful evidence for the scanner. A marker after a packet shows progress only. Already-valid REWINDs do not test late validity or the GE hang. | Hardware probe can hang rings. No execution. |
| `2587d39ad` | **Skip wholesale.** README and `docs/how-it-works.md` explain distribution and backend behavior. Stream, hang and legacy mode notes follow the forwarder. The diff removes the Yotei additional-content guide. Keep local translator and packaging documentation. | Low code risk, high documentation mismatch. |

## Etisare dev — 73 non-merge decisions

**Already** means equivalent behavior for the purpose named. **Overlap** means some policy, wiring or implementation differs. **Skip** defers the change for this audit. **Port** identifies an independent candidate. Feature stacks are triaged as units where the local runtime does not implement their prerequisites.

| Commit | Decision and reason |
|---|---|
| `f424b74fc` | Overlap — title-ID cleanup appears partly in local release files. Avoid broad renames. |
| `34c55396d` | Skip — audio channel README clarification only. |
| `b5547dc7c` | Skip — automatic Decky install/update depends on a different deployment flow. |
| `b714dab17` | Skip — manual-rate restriction belongs to the newer auto-vblank implementation. |
| `e52461738` | Already — `libAmpr.cpp` defaults lookahead to 2. Preserve explicit overrides. |
| `33c915334` | Overlap — tiled import, timestamp and long-wait diagnostics in `9c7d5cc10`. Saros floor/menu work remains separate. |
| `aa3dc835b` | Overlap — DCC compare and modes 1/2 adapted. No mode 3 plain-buffer release policy. |
| `15487cf27` | Already — PM4 test/bench off-link support via `NativeTimestampLogOff.cpp`. |
| `364295810` | Overlap — PPSA38500 lacks the forced high rate here. Regional 01547/29660 JSONs still contain it. No matching local video-out switch found. |
| `8123a3af8` | Already — modifier availability gates DCC carves. |
| `63840f0b2` | Overlap — Decky catalog includes local import choices. Upstream validation and mode 3 differ. |
| `e6ae3774f` | Already — replacement of unregistered carves in GEM and VideoOut. |
| `5a72161f4` | Overlap — DCC control propagation, modifier selection, decompression capability and copy fallback adapted. Driver behavior unverified. |
| `aea05543c` | Already — DCC comparison queue, completion and stuck diagnostics. |
| `8fdceae88` | Overlap — shared readers present. Local code defaults 0/0, upstream 1/3. Keep selector policy. |
| `f179b2726` | Overlap — GTT import carve option and catalog present, different plugin plumbing. |
| `66c746ff4` | Already — `TestPosixRename` looks up the libkernel export. |
| `02218c4c4` | Already — AMPR signed shared-counter case uses 64-bit semantics. |
| `f1483db1f` | Already — mode-aware guest mutex handoff check and CMake coverage. |
| `7ff180dbc` | Skip — alternate MAKO presenter/FG stack would cross local FSR3 and overlay paths. |
| `47d14b012` | Skip — MAKO mode and motion-resolution rows need that backend. |
| `bc87ccbd0` | Already — equivalent render-thread frame-check reset in `gtaRenderScaleProbe.h`. |
| `1693f6fc1` | Overlap — local live-reset catalog and selector support, different Decky validation. |
| `6951ef4ee` | Already — `ListDisplayCopies` guards learned DCC words with `c.meta_size != 0`, predating the port. |
| `e3e3dd26d` | Already — trampoline timeout and load-only rehead protections are enforced locally. Avoid adding an off-by-default guard. |
| `181a87f01` | Already — `src/common/archive.cpp` drops cache for large ZARs on Linux, locally on by default. |
| `2e5fab350` | Already — `nativeUpscaler.cpp` logs `profile_available` for unselected profiles. |
| `e23bcaf0d` | Overlap — ZAR row exists. A switch to disable stream safety is unnecessary. |
| `f7f1330bc` | Already — upstream credits local `a571d8d36` for optical flow and fused FI work. File contexts differ. Avoid double application. |
| `47245989f` | Overlap — local temporal inputs, camera, mask and despeckle exist. Live controls and defaults differ. |
| `1b4ef419b` | Already — local PSML, bridge, native packet interception and `KYTY_NATIVE_PSSR` cover probe, linear and HLX HDR. |
| `de5345c8b` | Overlap — upstream `KYTY_PSSR_BASE` conflicts with guarded GTA and multi-title unlock installers. |
| `fa144bd52` | Already — `beta/hlx-helper/hlx_ffx.h::HlxDispatchFlags` sets SDR-only sRGB at dispatch. |
| `2fb62b328` | Skip — RPF9 reader/rebuilder for the glyph stack. |
| `5cf02b91b` | Skip — ABC movie codec for that stack. |
| `a2d0ede70` | Skip — SVG shapes and prompt movie writer depend on it. |
| `273e81e20` | Skip — pad prompt replacement needs the archive stack and loader integration. |
| `32d61d25f` | Skip — prompt menu without pad-glyph runtime. |
| `df10df1e8` | Skip — MAKO latency logging. |
| `c05b1ce40` | Skip — MAKO VRR pacing would need its own cadence comparison. |
| `87cdc327f` | Skip — separate in-process MAKO runtime. |
| `cebe9538c` | Skip — MAKO HUD mask consumes HUD-less frames. Keep local FG capture. |
| `334dbab29` | Skip — Decky gating for missing glyph recipes. |
| `28c7c9416` | Skip — settings controller picture depends on glyph selection. |
| `1e5bd4bf8` | Skip — assets for that replacement. |
| `f719d525e` | Skip — MAKO pacing diagnostics. |
| `4a9f4a762` | Skip — MAKO draw-ahead scheduling. |
| `e8dd0979e` | Skip — MAKO pacing lead. |
| `0d03d5c41` | Skip — MAKO refresh-derived minimum wait. |
| `346c0702e` | Skip — bridges two foreign routes, MAKO and upstream PSSR base. |
| `5afeacd4a` | Skip — MAKO scene-blit cleanup would be unsafe to generalize to local PSSR HUD-less capture. |
| `1a82909c4` | Skip — held-out MAKO frame dumps. |
| `0e34cb5de` | Skip — MAKO guide resolution setting. |
| `e3b9da8ff` | Skip — model download and licence UI require the MAKO stack. |
| `497dbd548` | Skip — glyph size adjustment depends on movie generation. |
| `77c31cc24` | Skip — controller test stub for the absent PadGlyphs runtime. |
| `dad3149d2` | Skip — shared image catalog would replace local launcher policy. |
| `3dad4323b` | Skip — option and memory resolver requires the new catalog. |
| `5e52083ec` | Skip — MAKO default changes presuppose runtime, mask and pacing. |
| `919bbcaee` | Skip — default-on glyph selection without its runtime. |
| `4f412a26c` | Skip — wrapper-owned render-resolution key requires matching runner ownership. |
| `dd3a43b7c` | Skip — settings migration and image-source keys risk existing saved choices. |
| `d5b003961` | Skip — unified CAS/upscaler sharpening needs the resolver. |
| `f3f68d1a4` | Skip — V2 graphics tab depends on the image plan and menu stack. |
| `b91973329` | Skip — Decky plan file needs the catalog producer. |
| `6d956c046` | Skip — game page needs matching catalog, plan and API. |
| `4815cdfb7` | Overlap — compare FSR 3.1 preset/output/HDR validation separately against our selector before adapting. |
| `13155dbbd` | Skip — Yotei preset display follows the upstream resolution UI. |
| `9ddc9ca83` | Overlap — local regional JSONs exist. Do not extend exact-build loader acceptance via UI aliases. |
| `7ff05e69b` | Skip — Game/Fixed rows depend on the resolution resolver. |
| `574b4c013` | Overlap — local fixed FSR3 on PSSR already has explicit opt-in, depth and motion handling. Upstream uses its MAKO-aware session. |
| `a29f4d442` | Skip — conditional MAKO HUD buffer allocation. |
| `7c9a3aa86` | Overlap — local selector pairs PSSR with fixed FSR3. Upstream catalog rule needs its own resolver. |

## MastaG-only decisions

| Commit | Decision and reason |
|---|---|
| `a89200613` | Already — Hades II PPSA36082 uses `KYTY_NATIVE_GPU_DISPLAY_COPY=1`. |
| `c54503c23` | Already — Silksong PPSA12544 uses the same plain display copy. |
| `8a4def73b` | Already — Expedition 33 PPSA17599 requests 3072 MiB less direct memory. Local `Memory::Initialize` restricts that title to the exact amount and base mode. |
| `18ff0ebcc` | Skip — upstream runner exports `RADV_BC250_KYTY_DCC_IMPORT` by default. Local selector requests it only for DCC 1/2 or comparison on eligible paths. Preserve the override and fallback. |

### What `9c7d5cc10` actually covers

The hash matches above are content attribution, not proof of cherry-pick history. Comparing the parent and result shows three groups.

* **Presentation** — parts of `33c915334` and `aa3dc835b`, off-link support `15487cf27`, modifier check `8123a3af8`, carve replacement `e6ae3774f`, layout handling `5a72161f4`, diagnostics `aea05543c`, setting readers from `8fdceae88` and GTT from `f179b2726`. Inspect `gemBacking.h`, `nativePm4.cpp`, `nativeShadow.cpp`, `videoOut.cpp`, `window/{vulkanWindow,swapchain}.cpp` and `tests/NativeGpuPm4TranslatorTests.cpp`. The no-metadata guard from `6951ef4ee` was already functional in the parent. The port touches its wording and DCC word loads.
* **Reset and UI** — `bc87ccbd0`'s pending reset at the render-loop frame check is adapted in `src/loader/gtaRenderScaleProbe.h::InstallFrameCheck`, with `tests/gtaRenderScaleProbeTest.cpp`. The Decky catalog, selector and launcher expose local counterparts of `63840f0b2`, `1693f6fc1` and the ZAR part of `e23bcaf0d`. This leaves differences in upstream Decky Python validation, the Saros UI and default-on DCC mode 3.
* **Other verified overlap** — `tests/KernelFileSystemTests.cpp` carries the three test fixes above. The three MastaG title JSONs were added here and compare byte-for-byte equal to `18ff0ebcc`. The runner's general RADV opt-in was not imported. Keep the local plain fallback and Vice Suite composition in `window/swapchain.cpp` and `externalOverlay.cpp`.

One PSSR difference matters for interpreting `574b4c013`. Local `nativeUpscaler.cpp:6977–6995,8093` requires `MatchProjection` and live camera agreement, uses reverse-Z range indices 1 then 0 and takes the matched FOV. Upstream stores the packet range in order and uses the profile FOV. Preserve the local checks and conventions unless a paired projection and guide test proves equivalence.

## Port order, blockers and future GTA VI A/B plan

**Scope boundary.** These are proposed experiments. No performance number here is a result of a new run. All three Git snapshots were available. The integration blockers are the missing cross-commit APIs, conflicting publication and packet semantics, and lack of direct-path parity for PSSR, GS masking, stream ownership and exit handling. Source review cannot establish how frequently this title calls the HLE setter, how many shootdowns a particular window configuration avoids, or whether the stock KFD relay fails on the target machine. Hardware behavior and performance remain unverified.

**Controls for every comparison.** Use the same build configuration, scene/save, warm-up, route, render and output sizes, budget, presenter, refresh, overlay state and APR lookahead. Alternate baseline and candidate at least three times over matched steady-state and streaming windows. Keep `KYTY_NATIVE_GPU_GS_CUS_PER_SH=6` (24 total across four arrays, mask 0x003f) throughout and verify the startup mask. This is the brief's protection, not an automatic global default. Do not test above it. Keep stall teardown and guards intact.

Establish the PSSR reference with `KYTY_GTA_PSSR_BASE=hlx-hdr`, `KYTY_NATIVE_PSSR=hlx-hdr`, DLSS Performance 1080p to 2160p, 12800 MiB and the existing helper settings. Compare like-for-like first with FG off, then with fixed FSR3 2× at 1440p (`KYTY_FRAMEGEN=fsr3`, `KYTY_PSSR_FRAMEGEN=1`). Preserve live settings, tracker and merged EOP choices within each pair. Confirm actual live mode and completed dispatches, guide pairs and consumer EOPs. Capability flags alone are insufficient, as the [December 16 trace audit](astra-critical-path-20261216.md) shows. Check TAA separately for regressions.

Report median/p95/p99 real-frame intervals, frames over 40 ms, gfx busy and wait intervals, translation/queue/submit times, CPU and peak memory. Separate generated presentation rate from real frames. Use `KYTY_NATIVE_GPU_FLIP_STATS=1` and `KYTY_AMM_STATS=1` consistently. For attribution use matched diagnostic passes with `KYTY_CRITICAL_PATH=1` and an existing absolute `KYTY_CRITICAL_PATH_DIR`, or `KYTY_NATIVE_GPU_FLIP_TRACE=gpu` and `KYTY_NATIVE_GPU_SPAN_DUMP=1`. GPU trace instrumentation changes IBs. Recheck gains with it off. Never infer CPU shootdown counts from DRM wait counts.

| Order | Isolated change and prerequisites | Comparison and decision metric |
|---|---|---|
| 0 | Measure current code before porting. Confirm resolved flags, VA effective status, WinMap coverage and actual PSSR/FG state. | `KYTY_NATIVE_GPU_REWIND_STREAM=1` versus 0. With closed streams only, vary `KYTY_NATIVE_GPU_REWIND_POLL_US=2000` versus 100. Open continuations use a fixed 100 µs wait in `Work`. Record deep stops, inlining waits, worker sleep and ring idle separately. |
| 1 | Adapt only the AGC setter and matching worker wake together. First test early, late, unmatched, nested, repeated and direct stores with a synthetic producer. | Baseline versus patched build at the same polling settings. No existing wake switch. Timestamp setter, worker observation, next handoff and GPU start. Count setter hits per invalid stop and p95 valid-to-seen latency. Stop here if the setter is rarely used or gfx idle is unchanged. |
| 2 | Trial `a57cce471` independently. Exercise `EventFlagTests`, `SemaphoreTests`, over 16 concurrent wakes, timeout, cancel and delete. | First `KYTY_EVENT_FLAG_WAKE_UNLOCKED=0/1` locally with `KYTY_SYNC_FASTPATH=1`. Then compare builds for semaphore and overflow paths, repeating with fast paths off. Track lock hold, wake latency, producer readiness and CPU. |
| 3 | Isolate existing mapping paths, then test `6068915c8` lookup/cache only. Extend `NativeGpuMappingIndexTests` for backing and wait-point split, remap, holes and stale carves. | With VA_DEFER=0 compare `KYTY_AMM_WINMAP=0/2/1`, then `KYTY_AMM_WINMAP_BATCH=0/1` in mode 1. Compare U1 on/off with VA_BATCH=1, then VA_BATCH=0/1 with U1 off. Use `KYTY_AMM_FAST_RESERVE=2` for equivalence before 0/1 timing. Record maps, pieces, calls and µs/map, waits, faults, lock stalls, batch sizes, CPU/GPU window coverage and independent shootdown counts if available. |
| 4 | Extract `IsWatched`, alias runs and write notifications. Verify ordering, watched/unbacked fallback, partial reads, cross-window and concurrent remap cases. | Only after adaptation compare `KYTY_APR_ALIAS=0/1` with `KYTY_AMM_APR_ORDER=1`. Record APR throughput, page faults and completion tails. Compare data and invalidations. Keep polling and lookahead fixed. |
| 5 | Consider mapper point handoff only after robust timeout propagation. Use mock DRM tests in `NativeGpuMappingSyncTests` and `NativeGpuWinMapTests`. Check unbind during wait, failure after partial issue, read/event visibility and KFD flush failure. | Compare existing batch end versus handoff by build at VA_DEFER=0. Separately test `KYTY_NATIVE_GPU_VA_DEFER=0/1` with `KYTY_NATIVE_GPU_VA_EXPLICIT=1` and U1 off, requiring an effective toggle. Log waits moved to consumers, stale stream breaks and max submit latency. Never credit an earlier return alone. |
| 6 | Prototype dry-counter instrumentation, then adaptive cuts in the existing translator. Preserve age, COND_EXEC, gates and preamble constraints. | Compare `KYTY_NATIVE_GPU_CHUNK=guest` versus `off` with `KYTY_NATIVE_GPU_CHUNK_DW` unset. Independently compare `KYTY_NATIVE_GPU_CHUNK_STREAM=1/0` under guest chunking, then adaptive versus fixed by build. Hold `KYTY_NATIVE_GPU_ACB_THREAD=0` and check `KYTY_NATIVE_GPU_ACB_AHEAD=1/0` separately. Measure dry time, first handoff, CS count, GPU cost and waits on compute. |
| 7 | Only after parity, pair full AGC, SafeForms, forwarder, guest views and waiter bitmap with a separate backend. Use AGC words, safe forms, forwarder, local translator, PSSR bridge and synthetic stream tests first. | Compare builds, with CP shadow load and identical policies. Check typed-base elision 0/1 on local `KYTY_NATIVE_GPU_TYPED_BASE_ELISION` where applicable. Require matching packet/state effects, outputs, camera, guides, waits and exits. Unsupported forms, stale output or unverifiable GS masking block a title trial. |

Independent maintenance can proceed separately. For KFD, compare mocked legacy, user-page, failed allocation/registration and failed mmap cases on both relay and every-ring paths before considering a stock-IRQ comparison. For audio compare builds with `KYTY_ACM_STATS=1` and the same RT policy, varying local `KYTY_ACM_TWO_LEVEL=0/1` separately. Check decoded samples, reverb tails and dropouts. Use synthetic time and report counts for `PadHapticsTests`. Helper, probe, documentation and duplicate changes need no gameplay arms.

Accept a performance change only when the improvement repeats beyond baseline variation and survives uninstrumented runs without new stalls, missing inputs, artifacts, resets, timeouts, teardown failures or worse frame-time tails. If the delay is mostly before the title sets valid, prioritize producer scheduling and streaming over a translator replacement.

## Implementation, 18 December

Two Codex sessions implemented in this tree in parallel (16:13 and 16:29, both cut off at 16:41 without a report). A later pass (17:55–18:20) imported Etisare's in-process MAKO FG runtime. Claude reviewed the combined diff, fixed what follows and committed it. The sessions touched disjoint code. The only shared hunk is the `criticalPath.h` event enum (`FgInput` from one, `RewindSet` from the other), which needed no reconciliation.

**Defaults.** Every port below is opt-in or default-equivalent except two small default-path changes, called out in the table: AJM wakes one worker per chain, and the stock KFD relay uses the kernel's slot index and destroys an event it cannot arm. PSSR route (GTA VI install rule, `BasePssr` table, Wolverine unlock up to `1770e82cc`), live FG/resolution controls, GS CU mask filtering, stream trampolines and presenter defaults are unchanged.

### Per-commit decisions

| Upstream | Decision | Switch (default) | Notes |
|---|---|---|---|
| `77c6e3d54` + `8bdeda063` (REWIND wake ends only) | **Ported, opt-in** | `KYTY_NATIVE_GPU_REWIND_WAKE=1` (off) | `nativeRewind.h::RewindWake`. AGC's setter (`ShadowPatchRewind`) sets the valid bit atomically, keeping the other 31 control bits, and wakes the held worker only when the packet matches its registration. The worker re-checks before sleeping and keeps its timed poll for direct guest stores. Fixed after review: the wake was default-on (no measurement justifies it), `Arm` lacked a seq_cst fence pairing with the setter's RMW + load (a missed wake on non-x86 memory models), and the synthetic test could join the producer while holding the mutex after a spurious wake (deadlock). Always logged: `REWIND wake=… HLE valid sets=… matches=…` per stats period, and P0 `RewindSet` records, so the setter's usage can be measured with the wake off. |
| `8bdeda063` (StreamDry) | **Instrumentation only, opt-in** | `KYTY_NATIVE_GPU_STREAM_DRY_STATS=1` (off) | PFP progress word at scratch 2104 (asserted clear of the inject word and trampolines) before each stream wait. Logs `PFP at stream wait before publication hits/samples`. Never used to retire a slot. Adaptive cuts await data. |
| `8bdeda063` (direct backend) | **Blocked** | — | See Superkeka §1: no PSSR marker handler, per-packet hooks (TAA/HLX/FG), typed-base elision and GS mask coverage on direct spans. |
| `a57cce471` | **Ported, opt-in** | `KYTY_EVENT_FLAG_WAKE_UNLOCKED=1`, `KYTY_SEMAPHORE_WAKE_UNLOCKED=1` (off, live) | `waitSlot.h::WaitWakes` replaces the event flag's 16-entry `LateWakes` (which silently fell back to locked wakes past 16) with 16 inline + overflow, and covers Set, Clear, Cancel, Wait, timeout and delete on both objects, fast paths included. `HadWaiters` bitmap not ported (consumer is the direct backend). |
| `6068915c8` (index backing) | **Ported** | always | `GpuMappingIndex::Range::backing` as a fifth field after the local `wait_point`, so local readiness is not corrupted. Splits keep `wait_point` and shift `backing` on the right fragment. `TryLookupDirect` never blocks. |
| `6068915c8` (piece cache) | **Ported, opt-in** | `KYTY_NATIVE_GPU_PIECE_CACHE=1` (off) | 16 entries keyed by backing range, refilled only under `m_lock`, cleared before every carve, punch and promotion. |
| `6068915c8` (indexed small reads) | **Ported, opt-in** | `KYTY_NATIVE_GPU_INDEX_READ=1` (off) | ≤256-byte `ReadGuest`/`TryReadGuest` from the alias, staged and discarded if the index generation moved. Claude added mover exclusion (`DirectWriteEnter`, non-blocking, falls back to the locked path) because the generation does not change for a promotion or display carve of an unchanged view. |
| `6068915c8` + `8bdeda063` (`IsWatched`, APR alias) | **Ported, opt-in** | `KYTY_APR_ALIAS=1` and `KYTY_AMM_APR_ORDER=1` | `PageManager::IsWatched`, `RenderContext::IsWatched`. `TryPreadAmmAlias` holds the memory-operation lock with try-lock only, clips to a ready published view and one WinMap piece, ≤256 KiB per call, excludes the mover, falls back on watched pages and invalidates if a watch appeared during the read. |
| `6068915c8` (`ReserveAutomatic` cache) | **Not ported** | — | Local `KYTY_AMM_FAST_RESERVE` 0/1/2 already covers it, with a compare mode. |
| `6068915c8` (`DeferVaSync::Take` point handoff) | **Blocked** | — | Upstream `WaitMapsLanded` discards `WaitVaUpdates` failure and can mark a submission landed. Needs timeout propagation before publication first (audit order 5). |
| `63a114cdb` (AMM pending lists) | **Not ported** | — | Superseded locally by per-range wait points; mixing models is high risk. |
| `63a114cdb` (KFD signal page) | **Ported** | stock retry: `KYTY_NATIVE_GPU_STOCK_SIGNAL_PAGE=1` (off) | `KfdEopEvent::Open` merges the local every-ring ENOMEM retry (unchanged behavior, legacy first) with the stock relay. **Default-path change on the stock relay:** mailbox at `event_slot_index` (equal to the id for signal events), and the event is destroyed when it cannot be armed instead of leaked. |
| `c7769d204` | **Ported, opt-in** | `KYTY_PAD_BT_RUMBLE_LIMIT=1` (off) | 16 levels, 100 ms on Bluetooth motors, immediate stop kept. SDL is not queried on the default path. |
| `475ec5158` (Decky) | **Ported** | parallel: `KYTY_DECKY_PARALLEL_DISABLE=1` (off) | `call_each` with fresh ids per connection. Disable stays serial by default (teardown dependencies); recovery state is written before each batch. |
| `475ec5158` (lodhw) | **Ported** | always | `ReopenCardIfGone` reopens debugfs after amdgpu rebinds (resume), under `g_hw`. Source only, helper not reinstalled. |
| `475ec5158` (`white-bench.sh`) | **Skipped** | — | Switches to the forwarder's log format. |
| `e2e0af0c1` (AJM wake) | **Ported** | always | **Default-path change:** `notify_one` per chain, capped at the worker count, instead of `notify_all`. Workers wait with a predicate, so no wake is lost. |
| `e2e0af0c1` (ACM tails, decoder pool, rtkit) | **Not ported** | — | ACM: local `KYTY_ACM_TWO_LEVEL` already partitions; replacing needs an output/latency comparison (`acm_conv_reverb` test now runs in ctest as the baseline). Decoder pool: needs reset/error-reuse tests. rtkit: scheduling policy change, excluded. |
| `c7f049d86`, `7fac0a291` | Already present | — | |
| `b98e724bd`, `2587d39ad` | Not ported | — | Probe needs hardware; docs describe the forwarder. |
| Etisare `4815cdfb7` | **Not ported** | — | Fixes `kytyps5-run.sh`, which has diverged here (patch does not apply) and is not the BC-250 launcher's route (`beta/packaging/selector-relocated.sh`). Follow-up: check whether the selector has the same `hlx_`-only checks for `fsr3`. |
| Etisare MAKO runtime (`87cdc327f`, `cebe9538c`, `5afeacd4a`, `1a82909c4`, `0e34cb5de` and the runtime state at `5ffa7aab1`) | **Imported as an opt-in experimental backend** | `KYTY_FRAMEGEN=mako` (off) | See the comparison below. Pacing/VRR commits (`c05b1ce40`, `f719d525e`, `4a9f4a762`, `e8dd0979e`, `0d03d5c41`), the host-program route, model download UI and default changes (`5e52083ec`) are not ported. |
| Remaining Etisare rows | Unchanged from the table above | — | |

### MAKO FG comparison

Three different things share the name.

| | Local FSR 3 FG (default when FG is on) | Existing external MAKO layer (Yōtei LSFG route) | Etisare in-process MAKO runtime (now opt-in) |
|---|---|---|---|
| Where it runs | Presenter, Kyty's device and queue | Vulkan layer (MAKO Renderer 4.6.0 + lsfg-vk) on the swapchain | Presenter, Kyty's device and queue (`makoRuntime.cpp`, `swapchain.cpp::TryMakoFrameGen`) |
| Inputs | Title guides: motion vectors, depth, HUD-less frame (`FgTake`); PSSR route hands over its own guides (`MatchFgOfferLocked`) | Final swapchain images only, its own optical flow | The same `FgTake` guides converted to a flow tensor (`makoFlow.comp`), plus a HUD mask from the HUD-less difference (`makoHud.comp`); MAKO's learned compositor (`transport.spv`, 211 weights) |
| Guide resolution | Guide size, fixed 1440p on the PSSR route | Flow scale setting (Yōtei: 50%) | Guide size |
| HUD | HUD-less input to FSR 3 | None (whole image interpolated) | Mask keeps HUD pixels static (on by default inside the backend, `KYTY_MAKO_FG_HUD_MASK=0` turns it off) |
| PSSR / TAA | Both (PSSR: fixed 2× at 1440p, `KYTY_PSSR_FRAMEGEN=1`) | Independent of the upscaler | TAA/guide route only. **Not on the PSSR route**: the PSSR guide hand-off is FSR 3 only, so Claude reverted the imported acceptance of `mako` in `gtaPssrInstall.h` and `TryPssrHlx`. With `KYTY_FRAMEGEN=mako` the GTA PSSR install rule is exactly as before (not installed). |
| Latency | One real frame held (generated at the flip's vblank, real at the next) | Adaptive/fixed, its own queueing | Same 2× structure as FSR 3 (`fg_real`, `PresentPendingReal`) |
| VRR / FIFO | Local VRR anchor, FIFO preference for PPSA38500 | Layer's own pacing | Uses the presenter's present mode and tick unchanged. Upstream's MAKO VRR pacing not ported |
| GPU cost | Measured locally for FSR 3 earlier (handoffs) | Not measured here | **Not measured here.** Upstream reports ~0.2 fps difference against its host program on GTA VI (n=3+3); not a local result |
| Live controls | Live FG on/off and lines | Launcher menu | Selected at launch only. A live FG quality switch restarts FG as FSR 3 (`SetFrameGen(Fsr3)` in the switch), which is the safe direction. The menu saves `mako` while it runs |
| Licence | FidelityFX (MIT) | MAKO Renderer GPL-3.0-or-later + the user's commercial Lossless Scaling DLL | Kyty-side code GPL (Etisare's shaders and runtime); MAKO FG's `transport.spv` and `weights.bin` are **CC BY-NC 4.0**, loaded at run time from the user's package (`KYTY_MAKO_FG_PACKAGE`), never shipped. Keep it out of public packages' defaults and never bundle the model. |

**Decision.** Keep the runtime as an optional backend because it is isolated (`KYTY_FRAMEGEN=mako` only, no default or menu path selects it), builds, fails closed without the package or guides, and is the only interpolation route here that masks the HUD without FSR 3. Defaults stay FSR 3. Fixed on import: PSSR acceptance reverted (above); the game menu saved `fsr3` while MAKO ran (now `mako`); `makoFrameGen.h` declared upstream's unbuilt host `Generator`, `Selected`, `Paced` and `PaceMode` (removed, with the dead `LocalSelected`); comments presented upstream's fps figures and "default since" dates as local facts (now credited to upstream).

**Blockers for any recommendation.** No GPU run was allowed: no output-quality, GPU time, latency or pacing data. A held-out comparison (`KYTY_MAKO_FG_DUMP` + `KYTY_MAKO_FG_HOLDOUT=1`) against FSR 3 on the same capture is the first measurement to make.

### Tests run (Release, clang, `build/audit18`)

All on the CPU with mocks; no GPU device, game or system change. Build: `ninja kyty_emulator` plus the test targets in `build/audit18/rebuild.sh` (Release, clang, `-j6`), clean.

| Check | Result |
|---|---|
| ctest, 30 suites: PM4 translator (REWIND stop/early/late/repeated/direct-store, PSSR marker, GS mask cases), mapping index (backing split, fence), mapping sync + `--views` (KFD signal page: legacy first, ENOMEM-only retry, partial registration, stock slot index and rearm; alias views, indexed hits under the GEM lock, piece-cache invalidation on move and carve, APR alias partial/watched/unbacked fallback, mover precedence), WinMap, `mode3` flush, page manager (`IsWatched`), stream policy (dry marker), PSSR bridge/live/merged EOP/Go, HLX packets, FG quality, flip trace, VRR, live-resize guard, completion, submission lifetime, jobs-ahead, ACB null gate, overlay layout, AMPR wake, direct read, sync-on-address, AJM decode, ACM reverb, pad haptics default + `KYTY_PAD_BT_RUMBLE_LIMIT=1` | **30/30 passed** |
| PM4 translator suite run 8× concurrently (scheduler pressure on the rewritten REWIND wake test) | 8/8 passed (each ~20 s; two pre-existing 10 s REWIND-timeout cases, same duration before these changes) |
| Event flags and semaphores linked against the current emulator objects (`build/audit18/sync.sh`), `KYTY_SYNC_FASTPATH` 0/1 × unlocked wake 0/1 (24 waiters for cancel/delete, more than the 16 inline wakes) | **8/8 passed** |
| `tools/critical-path` unittest (with the recorder harness, `P0_TEST_DIR`) including `pacing.py` | 18/18 passed |
| `tools/kytyps5-native/tests/test_decky.py` (`call_each`, serial default, parallel opt-in) | 2/2 passed |
| `kyty-lodhw.c` syntax check (`cc -Wall -Wextra -fsyntax-only`) | clean |

Not run: anything on the GPU, the MAKO runtime (needs a device, guides and the CC BY-NC package), full `kyty_tests` (≈2000 steps of per-test recompilation; the relevant subset above was built instead).

### Remaining blockers

* **Performance.** Nothing here was measured on hardware. Every opt-in needs the A/B in the plan above before it can become a default. The REWIND counters now log with the wake off, so order 0/1 can start from one baseline run.
* **Direct backend** (`8bdeda063`, `77c6e3d54` builders): blocked on PSSR marker handling, per-packet hooks, typed-base elision and GS mask coverage on direct spans.
* **Mapper point handoff** (`DeferVaSync::Take`): blocked on timeout propagation before publication.
* **Indexed reads** (`KYTY_NATIVE_GPU_INDEX_READ=1`): a read racing an unmap that has not yet bumped the generation can return bytes of the old backing; the caller-side ordering must be proven before use beyond experiments.
* **ACM tail grouping, AJM decoder pool**: need an output and latency comparison.
* **MAKO**: GPU validation, pacing on VRR, and a licence decision before any public build exposes it.
