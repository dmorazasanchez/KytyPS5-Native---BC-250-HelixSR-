# Etisare / MastaG presentation and pacing integration (2026-12-13)

Branch `integration/etisare-mastag-present-20261213`, based on the public v0.1.8 source `59c6b10e`.
Upstream references read: `audit-next/etisare` = `98e2a762` (Etisare dev), `audit-next/mastag` = `0fb35c5a`
(MastaG bc250). The three trace commits' blobs exist only on Etisare's origin; they were fetched by object id from
`git.positron.app/Etisare/KytyPS5-Native.git` (the lazy fetch had tried MastaG's remote and failed).

**Nothing here was run in a game.** Every number below is from unit tests, the dry-run selector or the synthetic
translator bench on this machine; upstream's game measurements are quoted as theirs. All new behaviour is opt-in;
with no new variable set, the only runtime change is in the FLIP_TRACE=gpu diagnostic.

## Summary

| # | Upstream | Result here | Default |
|---|---|---|---|
| 1 | Etisare a0bf7127 `KYTY_VRR_ANCHOR` | Adapted (`ba660f2a`), plus a guard upstream lacks | off |
| 2 | Etisare bafc810e `KYTY_PRESENT_DIRECT_DETILE` | Adapted onto our existing direct upload (`3a931e91`) | off |
| – | (selector) | New switches forwarded when explicitly set (`8d6c701e`) | unset stays unset |
| 3 | MastaG 5c762a77 fast translator default + GTA `LABEL_AHEAD` | Not adopted: fast path stays opt-in; label-ahead has no code here | off |
| 4 | MastaG 8aa7247b GTA pacing restore | Not adopted: 2 of 4 knobs don't exist here, the other 2 are no-ops in GTA's default FG+VRR route | unchanged |
| 5 | Etisare 87276072, 9852f531 (trace) | Taken, with tests (`d7a5c109`) | trace only |
| 5 | Etisare 2b3ac23e (trace) | Not applicable: fixes gap-split code this tree doesn't have | – |
| 5 | KFD stall cleanup, DS4 / Steam Grip ports | Already equivalent here; not re-picked | – |

## 1. VRR anchoring (`KYTY_VRR_ANCHOR`)

Upstream's cause holds for our tree: `PresentThread` set `vrr_last_vblank = now` and `vrr_flip_time = now`, so the
thread's wake-up lateness accumulates into every VRR period. `KYTY_VRR_ANCHOR=1` counts a vblank from its due time
when the thread woke < 0.5 ms after it; `=0` prints the lateness line only; unset/malformed changes nothing.

Adaptations for our tree:

- **No shortened flip interval.** The flip-due check still uses the real time, but the recorded flip time is
  `FlipShownAt = clamp(due, at, now)`: never earlier than that flip's own due time. Upstream records the anchored
  vblank time directly, which can make the next flip due up to 0.5 ms early when a flip becomes due between the
  scheduled vblank and the wake-up (also the case for a run-time flip-rate change).
- **Early real (`KYTY_FG_VRR_EARLY_REAL`).** Its spare-slot test measures `now - vrr_last_vblank`; for an idle tick
  that is one period plus this wake-up's lateness with or without anchoring, so its decisions are unchanged (tested).
- **Untouched:** fixed-rate path (VRR off, `KYTY_VRR=0`, pegged titles), dynamic FG (pauses VRR). Direct present
  (`KYTY_DIRECT_PRESENT=1`) still records its flips at the real time, as upstream. Fixed 2x FG under VRR gets the
  anchored cadence.
- **Unset is bit-identical:** `at == now`, and `FlipShownAt(now, now, due) == now`.
- **No catch-up burst:** a wake-up ≥ 0.5 ms late is not anchored; wake-ups are never closer than
  `MIN_VBLANK_GAP - 0.5 ms`, and a stall adds no vblanks (tested).

Tests (`video_out_vrr_tests`, simulated lateness 0–90 µs, deterministic): idle 60 Hz averages exactly 16.6667 ms
anchored and drifts by the mean lateness unanchored; a 30 fps cap averages 33.333 ms anchored, >33.353 unanchored,
and no recorded interval is shorter than two periods; 36 ms late frames stay 36 ms; a 5 ms stall; a 30 → 60 run-time
rate change; the 600-vblank report window. Mutation checks: breaking the 0.5 ms bound, the due-time clamp, or the
anchor itself each fails the suite.

Upstream measured (Etisare, not us): Astro Bot 6 × 90 s 16.719 → 16.667 ms; GTA VI one pair p99 40.55 → 36.55 ms.

## 2. Direct detile (`KYTY_PRESENT_DIRECT_DETILE`)

Our tree already had most of this. Upstream counts five full-screen passes per flip in native primary mode; our
`KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD` (which the selector sets for GTA VI live graphics) already skips passes 3–4
(texture-cache image, frame copy) on native EOP flips. The remaining gain is pass 1, the mirror copy.

`KYTY_PRESENT_DIRECT_DETILE=1` (native primary only) makes the direct path detile straight from the imported dma-buf
at the piece's offset when the display buffer is one piece that lies within its buffer (`PresentSource::InPlace`);
otherwise the mirror, and with no native source the texture-cache path.

- **Guards kept from our tree** (`CanUploadNativeVideoOut`): uncompressed (no DCC/metadata), one sample, layer and
  level, render-target tiling, no channel conversion (so FG's A2R10G10B10 → A2B10G10R10 swap keeps the blit). Native
  EOP flips only, and only into the renderer's current command buffer. Upstream's non-EOP route and its
  `ObtainBufferForImage` fallback are not taken.
- **Headset** is now excluded from both direct paths (the existing one returned before `OpenXrQueueEyeSource`; only
  GTA VI enables it, without a headset).
- **Sync and lifetime** are the mirror path's: same imported buffer, read at the same point of the same command
  buffer; the tiler's own source barrier covers `[bo_offset, bo_offset+size)`, which `InPlace` keeps in bounds.
  Imports stay keyed by inode and hold a dup of the fd. Storage-buffer usage is added only while the switch is on.
- **Helix / HDR / FG history:** the frame image gets the same bits as from the mirror path (same detile, same copy),
  so downstream consumers see identical input; this is argued from the code, not observed in a game.
- Engagement and mirror fallbacks are logged once and counted every 3600 direct flips.

Upstream measured (Etisare): Saros 17.235 → 17.079 ms and gfx idle 1.10 → 0.93 ms against a 5-pass baseline. GTA VI
here is already at 3 passes, so expect less there.

## 3. Fast translator default and GTA label-ahead

Evidence for the fast translator (`KYTY_NATIVE_GPU_TRANSLATE_FAST`), built from this tree:

- `native_gpu_pm4_translator_tests`: all pass; 1,200 calls (277 refused) identical off and on.
- `native_gpu_pm4_translate_bench --compare --refuse 7 --acbs 18`: 8,629 calls (629 refused) identical results and
  translator state off and on.
- Paired timing, 6 alternating pairs, 300 flips each, one pinned core, `--acbs 18 --cold 32` (input written cold, as
  the title writes it on other cores): DCB translate median per flip 5.479 ms off vs 5.477 ms on (per-pair −0.4 … +0.3 %,
  noise); 18 ACBs a flip 1.494 → 1.443 ms (−2.7 … −4.5 % in every pair); one Translate of a one-draw chunk
  5.86 → 3.77 µs. Same digest `b3d47393ea667a19` in all 12 runs. Raw log: `pm4/bench-paired.log` in the build dir.
  So on a large cache-cold DCB the saving is lost in memory traffic; it shows on small calls and ACBs: worth about
  0.05 ms of a 33 ms frame here, not a frame-time change to expect.

Why it stays opt-in:

- The bench is synthetic (a Demon's Souls-shaped DCB set); there is no recorded game replay on this machine.
- **Safe Launch.** The launcher only ever exports `=1` and the selector strips it under Safe Launch; with a C++
  default of on, Safe Launch could no longer turn it off. Making it default needs a launcher change that sends `=0`.

`KYTY_NATIVE_GPU_LABEL_AHEAD` (5c762a77's GTA title default) has **no reader in this tree**: it is superkeka
cde861cd's label-release-as-written translator feature, which was never ported here. The title default would be a
silent no-op, and porting the feature (behind a historic GT7 freeze) is a separate translator change that needs a
replay. Not done.

## 4. GTA VI pacing restore (MastaG 8aa7247b)

MastaG restored four values their merge of Etisare's dev had changed for PPSA38500. Our tree never took those
defaults, and the knobs are not equivalent here:

| Knob | In this tree | Effect in GTA VI's default route (FSR 3 2x FG, VRR display) |
|---|---|---|
| `KYTY_VBLANK_HIGH_RATE=always` | no reader; behaviour already "always" (every title gets the configured rate) | none |
| `KYTY_FRAMEPOOL_GROW=1` | no reader; our FramePool already grows on demand and has its own ahead path | none |
| `KYTY_VBLANK_LEAD_MS=6` | implemented, opt-in, launcher + selector forward it | none: lead acts only on the fixed-rate path |
| `KYTY_FLIP_AHEAD=1` | implemented, opt-in, selector forwards it | none: acts only with frame generation off |

So the GTA title defaults are unchanged. The two real knobs are worth an A/B only in the routes where they act (VRR
off, or FG off), one at a time; see the configs below.

## 5. Flip-trace fixes

Taken: 87276072 (label writers in a direct-mapped 2^18 table: no 20–40 ms bulk free every few seconds under
`FLIP_TRACE=gpu`) and 9852f531 (wait for unfinished clock pairs within half the ring instead of 64, skip overwritten
ones). Logic is in `flipTraceRings.h`, tested by the new `native_gpu_flip_trace_tests` (a 96-buffers-in-flight reader
model loses 27,000 pairs with the old margin, none with the new; table lookups never return a wrong writer).

Not applicable: 2b3ac23e splits gfx idle gaps (`idle_game_ms`, `m_span_times`, `split_gap`): that code isn't in this
tree. Already present: `KYTY_NATIVE_GPU_STOP_SKIP_KFD` (= c6552242 / b187ed5a) and DS4 / Steam Controller grip port
handling via `PadPorts` and `AudioPortsForPad` (our own, finer design than 5e45a49c / 4b4d7280).

No FPS effect is claimed; these only change what the trace reports and its own overhead.

## Build identity

Built from commit `b9a10dee` (clean; the commit after it only edits this report), version string
`v0.1.8-preview-b9a10dee`, in `~/kyty/build/etisare-mastag-present-20261213/final/` (`manifest.json` lists every
recompiled object and why).

Method (`relink.py` in that directory): the read-only object cache of the FG latency worktree
(`fg-latency-20261213/.fg-local/emu`, built from `db4bfc97`) was checked first (its source worktree still at
`db4bfc97` and clean, all 1,057 objects VALID per `ninja -t deps`). Every object whose recorded dependencies include a
file that differs between `db4bfc97` and this tree, or the generated version header, was recompiled from this tree
(52 objects, including the three trainer files that differ in the public base); the rest were
reused. Each recompiled object wrote its own depfile, and the build fails if any of them took a project header from
the cache's tree. Nothing in the cache was written. No AppImage was built or installed.

| Output | SHA-256 |
|---|---|
| `kyty_emulator` | `2b9eb183ffbf76284979eb25123dc596a45668ce1de8fa64fdba6f10bbb67c5a` |
| `video_out_vrr_tests` | `ebdba0d4a0621e5fd847710abea624b9f978d4e635661225244ba1e424412106` |
| `native_gpu_pm4_translator_tests` | `260ededcd295cc91e6fd540ce4c7e825de116a00bd6e5f10ab78969007791bd1` |
| `gta_render_scale_tests` | `e74babbe05b990b906b8f946aa851e16b59bdc7d1584c0b39137f6462875fb58` |
| `performance_overlay_tests` | `bc94a4fa7afcc35692f6146096ec6b5b70ae69f542e61c77fe7dc089906f6b3e` |
| `native_gpu_flip_trace_tests` | `acd4b6850ee7466c9e6b2a2584c76bf6811e9bd2e33a58f7e54d2d54d6306485` |

## Tests run

All on the final build:

| Suite | Result |
|---|---|
| `video_out_vrr_tests` (VRR, anchor, early real, direct-upload guards, PresentSource, Helix descriptors, FG history, display lead) | ok |
| `native_gpu_flip_trace_tests` (new) | ok |
| `native_gpu_pm4_translator_tests` (every case fast off and on) | all passed |
| `gta_render_scale_tests` | PASS |
| `performance_overlay_tests` | all passed |
| `test_pacing_selector.py` (new), `test_winmap_selector.py`, `test_hlx_skip_guard.py` | OK |
| `tools/critical-path` `test_analyze`, `test_latency` | 2 errors: the recorder cases need `P0_TEST_DIR` (a compiled harness), unchanged by this branch; the rest pass |
| Trainer | no trainer, linker or ELF file touched by this branch (`git diff 59c6b10e..HEAD`); guards ABI `0x0170006` unchanged; the binary keeps the Kerosene probe / offline-trainer paths. The local-image trainer dry run was not repeated (it needs the game image) |

Not run: the full ctest set (most targets would need their whole source sets rebuilt from the cache), any game.

## A/B configurations to run (not run here)

Run each pair alternating, same scene, same save copy, at least 3 × 90 s per arm, with `KYTY_FRAME_TIMES` on in both
arms. For latency proxies add `KYTY_CRITICAL_PATH=1 KYTY_CRITICAL_PATH_DIR=<dir>` and analyse with
`tools/critical-path/latency.py` (frame-timing proxies, **not** input-to-photon). Through the launcher, the switches in
the left column now pass the selector when set (e.g. Steam launch options); diagnostics like `KYTY_CRITICAL_PATH` and
`KYTY_NATIVE_GPU_FLIP_TRACE` are still stripped there (`KYTYPS5_UNMAP_AB_TRACE=1` sets `KYTY_NATIVE_GPU_FLIP_TRACE=1`, not `=gpu`, plus FG timing).

| Pair | Arm A | Arm B | What to compare |
|---|---|---|---|
| P1 | (nothing) | `KYTY_VRR_ANCHOR=0` | stderr lateness lines only; establishes our wake-up lateness, no behaviour change |
| P2 | `KYTY_VRR_ANCHOR=0` | `KYTY_VRR_ANCHOR=1` | mean/p50/p99 frame interval (Astro 60, GTA VI 30 with FG), anchored count |
| P3 | `KYTY_FG_VRR_EARLY_REAL=1 KYTY_FLIP_SUBMIT_DEPTH=2` | same + `KYTY_VRR_ANCHOR=1` | the FG latency branch's arm with/without anchoring |
| P4 | (nothing) | `KYTY_PRESENT_DIRECT_DETILE=1` | log says "read in place"; frame interval, gfx idle (FLIP_TRACE), screenshots equal |
| P5 | `KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD=1` | `KYTY_PRESENT_DIRECT_DETILE=1` | non-GTA title: mirror vs in place |
| P6 | (nothing) | `KYTY_NATIVE_GPU_TRANSLATE_FAST=1` | translate ms (FLIP_STATS), frame interval; any refusal or freeze |
| P7 | `KYTY_VRR=0` | `KYTY_VRR=0 KYTY_VBLANK_LEAD_MS=6` | fixed-rate only: interval spread, one-refresh-late frames |
| P8 | FG off | FG off + `KYTY_FLIP_AHEAD=1` | only with frame generation off |

Never combine P2/P4/P6/P7/P8 knobs in one arm until each is validated alone. GTA VI: presets up to Quality 1440p only.
