# Changelog

All notable changes to **KytyPS5 Native BC-250** are documented in this file.

## [0.2.1] - 2026-12-30

### Native inline QSSR upscaler (user-supplied PRX)
- Added native inline QSSR upscaler (`KYTY_UPSCALER=qssr`, live-switchable in the PS menu and selectable in the launcher): runs a user-supplied `libScePsmlMfsr2b.prx` directly on BC-250 KFD compute with zero staging copies and no Wine/Proton helper (`~164 MiB` at 4K, `~2.9 ms`/frame; `~395 MiB` lighter than HLX DLSS).
- User-supplied setup (zero proprietary PRX bundled, enforced automatically by `check-package.py`):
  - Launcher GUI: **Settings → Updates → QSSR (Native ML — User-Supplied PRX)** status and **Add / Manage QSSR PRX** modal.
  - CLI: `AppRun --setup-qssr <prx | .lz4.zar | .zar | folder>` and `--import-upscalers --qssr <path>`.
  - Bundled self-contained `tools/qssr/extract-qssr.py` with direct `.prx` verification and pure-Python LZ4 / Python 3.14 `compression.zstd` fallbacks.
  - `doctor.py` reports `optional.qssr`, `updater.py` supports `import-qssr` / `remove-qssr` / `status`, and `selector-relocated.sh` falls back cleanly to game-native upscaling with setup guidance when no PRX is installed.

### Native KFD FSR 3.1.4 Frame Generation (no Vulkan bridge on Direct Present)
- Added native BC-250 KFD compute FSR 3.1.4 Frame Generation backend (`Fsr3Driver`) for Direct Present without a Vulkan bridge.
- Expanded KFD FG to support 8-bit `BGRA8`, 10-bit `A2B10G10R10` SDR and HDR PQ, fixed 2x and dynamic-phase (`Give`/`GenerateAt`) generation, and accurate KFD memory budgeting (`Fsr3::KfdBytesFor`).
- Fixed DRM handle close, KFD eviction stalls, arena coherency, stale scan-out frame reaping under VRAM pressure, and automatic async Vulkan FSR 3 handoff if Direct Present falls back to a Vulkan FIFO swapchain.

### Direct presentation & upstream MastaG `bc250` sync
- Integrated Direct presentation through Gamescope with `WaitUntilSafeForRendering` hold, HUD plane, 1080p HUD scaling, zero-copy frame generation, listener race fixes, and scan-out VRAM budget guard (`KYTY_DIRECT_PRESENT=1` enabled by default for PPSA38500).
- Rebased on MastaG `bc250` (`af1d316f2`) + PRs `#91`–`#96`: `KYTY_NATIVE_GPU_EMIT_STOP` on compute buffers (`#96`), settled vblank length & stall recovery for dynamic FG (`#95`), multi-pad DualSense audio (`#94`) and 3.5 mm headphone routing (`#92`), light bar restore (`#93`), and MAKO HUD-less scaling (`#79`/`#91`).
- Added AMPR `SCE_KERNEL_ERROR_EBUSY`/`EPERM` handling, lazy ZArchive cache initialization (`KYTY_ZAR_ONE_READ`), AJM sound memory table live switch, APR/AMM targeted worker wakeups, and `main-core-env.py` JSON `game.version` fallback.

### PSSR startup
- Ghost of Yōtei no longer reserves unused library blocks that overflowed the game's allocation table.
- Marvel's Wolverine can request a 2560×1440 output while loading. Fixed-resolution profiles still require the configured output.

## [0.2.0] - 2026-12-22

### New GPU core
- Superkeka's direct backend: the game's GPU command buffers run in place, without translating them first.
- Merged: MastaG bc250 (`b902c6b7c`), Etisare dev (`9a73f127a`), Superkeka dev (`bb7f645c3`) and Cralant's LSFG backend (PR 68). About 1,160 commits since 0.1.9.
- HelixSR and frame generation on a game's own TAA or FSR 3 inputs need hooks the direct backend does not have yet. For those games the package includes 0.1.9's core as a second one (`kyty_emulator_taa`), with 0.1.9's settings and the lock-up fix below. The start script picks the core.
- PPSA38500 (01.002.001) stays on that core completely. It could not be tested with the new one. Choosing Native-motion, MAKO or LSFG uses the new core.

### HelixSR and frame generation
- HelixSR on the game's own PSSR inputs in PPSA01547 01.003.001, Ghost of Yōtei 02.002.000 and Marvel's Wolverine 01.001.005. `HelixSR inputs = TAA` selects the older route in the last two.
- Live in the PS menu on that route: HLX FSR 4 / DLSS Model E, render size, frame generation method and size, cheats and graphics settings.
- New frame generation methods on that route: Native-motion 2x, MAKO (Flow, Game, Dynamic, Program) and LSFG 2x. In our offline benchmark Native-motion took 0.88 ms of GPU time per frame and FSR 3 2.55 ms. Its missing shadows are fixed.
- LSFG needs your own `Lossless.dll` and a library built from `tools/kyty-lsfg` (GPL-3.0-or-later, not in the AppImage). The MAKO model (CC BY-NC 4.0) is downloaded only with your consent.
- Automatic frame generation now comes with HelixSR only; a game's own upscaler runs without it.

### Works on more systems
- The launcher and the default routes need glibc 2.38 (0.1.9: 2.44). Checked on Ubuntu 24.04 and Fedora 43 with the package's self-tests. The 0.1.0 fallback routes and the MastaG reference engine still need 2.44.
- Kernels without the BC-250 page-table patches: the net for unmapped sparse pages (ebowwa, PR 20) is on by itself. `KYTY_NATIVE_GPU_PRT_NET_UNSYNC=0` turns it off.

### Fixes
- GPU lock-up after 61 empty stream closes in a row. 0.1.9 has it as well.
- Marvel's Wolverine: the guest clock follows the GPU clock again and the GPU pacer is skipped, which restores its frame pacing.
- Demon's Souls keeps the console's full memory.
- An existing save is never written in place when its safety copy cannot be made.
- The launcher closes when a game is started with `--runtime`.

### Memory, controllers, network
- The zswap shrinker's Auto is on only for Ghost of Yōtei, Demon's Souls (both regions) and Marvel's Wolverine, off for PPSA38500, and leaves the host alone for every other game. It needs the optional helper.
- Rumble limit for wireless pads, XInput rumble (Antonio Maglione), pad speaker port (Connor Howell), ambisonics (Cralant).
- Games are isolated from the network by default (txjc06, PR 69). `KYTY_NET_OFFLINE_ISOLATE=0` turns that off.
- Reader for unencrypted `.pkg` files (Sferralove). No keys are included and the launcher's library does not list them yet.

### Cheats and games
- 40 cheats for PPSA01547 01.003.001, 36 of them switchable while playing. All start off.
- Title defaults for PPSA02712, PPSA12544, PPSA17599, PPSA21564 and PPSA36082.

### Known limits
- Demon's Souls with HelixSR at 4K and frame generation together uses almost all GPU memory (14,183 of 14,336 MiB in our run). Frame generation pauses by itself when memory runs short. A 1440p output leaves more room.
- Not tested: PPSA38500, games on kernels without the BC-250 patches, and games on Ubuntu or Fedora.

## [0.1.9] - 2026-12-16

- **PPSA38500 (`PPSA38500 01.002.001`) PSSR-input HelixSR + fixed 1440p FSR 3 2x FG:**
  - HelixSR (DLSS Model E, Performance, `1080p -> 4K`) uses the game's native PSSR (`mfsr2`) inputs by default (linear HDR colour, depth, motion vectors, 32-phase jitter, and exposure) with checkerboard silhouette repair, fused PSSR+FG guides, merged pack/segment EOP (`KYTY_PSSR_MERGE_EOP=1`), and matched FG tracker GO (`KYTY_PSSR_FG_TRACKER_GO=1`).
  - Live switching in the PS menu supports fixed 2x FSR 3 FG (`1440p` default on 4K output / `2160p` full output), internal render resolution (`1080p` / `1296p` / `1440p`), and live DLSS <-> FSR 4 switching. Launcher **PPSA38500 HelixSR inputs = taa** retains the TAA route.
  - Native FSR 3.1 SDK optimisations: coalesced Vulkan barriers, RDNA2 `v_msad_u8` optical-flow search, fused depth clear/scatter, and eliminated redundant flow/working blits.
- **BC-250 performance, memory & presentation defaults (PPSA38500):**
  - Promoted validated BC-250 defaults for `PPSA38500`: `Mailbox` VRR, `KYTY_VRR_ANCHOR=1`, `KYTY_FG_VRR_EARLY_REAL=1`, zero-mirror multi-buffer `KYTY_PRESENT_DIRECT_DETILE=1`, `KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD=1`, `KYTY_NATIVE_GPU_VA_DEFER=0`, `KYTY_NATIVE_GPU_STREAM_REHEAD=1`, `KYTY_NATIVE_GPU_STREAM_SLOT_RELEASE=1`, `KYTY_NATIVE_GPU_STREAM_LIVE_FLUSH=2`, `KYTY_AMM_WINMAP=1` + `KYTY_AMM_WINMAP_BATCH=1` (both WinMap and LiveVmFlush fail closed cleanly on stock kernels or when `amdgpu.bc250_winmap=0`), `KYTY_AMM_U1=1`, `KYTY_AMM_DEMOTE=1`, `KYTY_AMM_RESIDENT_PACK=1`, `KYTY_SYNC_FASTPATH=1`, `KYTY_APR_ONE_POLLER=1`, `KYTY_AMPR_CROSS_WAKE=1`, and `KYTY_THREAD_LAYOUT=host` on 16-thread CPUs.
- **Upstream sync (through MastaG `e5246173` / Etisare `84e86e32`):**
  - Integrated lock-free `ListedHandlesGen`, `LiveVmFlush` `EOPNOTSUPP` latch, `CreatedHandles` deadlock fix, save-data commit safety, `performanceOverlay` 200 Hz polling fix, `ConnectHlx` KFD cleanup, `TextToSpeech2` 14-NID HLE, `avplayer` loop timestamps, fast guest `abort()`, GT7 / PPSA04264 title defaults, generic `KYTY_APR_LOOKAHEAD=2` default, Gamescope HDR socket retention, and Decky plugin rows for APR look-ahead/workers + R1 tab slide fix.
- **GitHub issue & PR fixes:**
  - Fixed quitting a game automatically re-launching it from stray/held Accept input on launcher return (**#19**).
  - Hid **Return to Desktop Mode** in Control Centre when already running in Desktop Mode (**#18**).
  - Made modal dialogs scrollable and grouped Control Centre actions into 2-column rows so all buttons stay visible at 1080p (**#17**).
  - Added Decky plugin build and installation instructions (**#12**).
  - Integrated **PR #20**: opt-in `KYTY_NATIVE_GPU_PRT_NET_UNSYNC=1` for stock kernels without explicit sync, split PRT refusal diagnostics, and unselected-profile / preset-patch mismatch logging.
  - Preserved the v0.1.4 ACM FFT slot fix (**#10**) so convolution reverb stays free of full-scale noise.

### Earlier 0.1.9 local preview notes (2026-12-14)

- PPSA38500 (`PPSA38500 01.002.001`): HelixSR now takes the game's own PSSR (mfsr2) inputs by default: linear HDR colour, depth, motion vectors, jitter and exposure from the title's PS5 Pro upscaler call, on the guarded base-PS5 path. This needs HLX DLSS, Performance (1080p → 4K), the default output and the 12800 MiB budget. Any other combination, or the launcher option **PPSA38500 HelixSR inputs = taa**, keeps the v0.1.8 route through the TAA pass inputs. HLX FSR 4 stays on the TAA inputs.
- On the PSSR inputs, checkerboard silhouette repair (removes the vertical pole-edge zipper) and the HDR tone-map bridge for DLSS are on by default. Native FSR 3 frame generation runs on this route as fixed 2x with 720p guides (less tested than frame generation off). The PSSR route keeps the original Helix hand-off (early start and release off), as validated.
- Matched captures (same save, replay and frames): against v0.1.8 Helix at night, 26–30% more fine detail (billboard and foliage) at about 1.5 fps lower; against the TAA inputs at noon, sharper geometry and texture and no pole-edge zipper. Known: a thin bright fringe can appear along dark wires over bright signs at night, and this route shows GTA's 4K film grain after upscaling.
- Includes the 53 commits since v0.1.8 (PSSR route, edge fixes, PSSR menu transactions and several opt-in presentation, pacing and stability ports that stay off unless set).

## [0.1.8] - 2026-12-13 (preview)

- Full cumulative v0.1.7 update, including Test B native FSR 3.1 GPU and CPU overhead optimisations, adaptive Helix backend, correct 4K sizing, memory and compatibility fixes, and rebuilt launcher.
- Bundled expanded offline native trainer: 43 menu actions and 254 vehicle entries. Derives the 6,827 native verification guards locally from the exact original executable. External weapons patch is not included.
- Focused native fixtures, actual trainer startup and 283 launcher checks passed. Broad gameplay validation is outstanding; optional WinMap and low-latency experiments remain off by default.

## [0.1.7] - 2026-12-13 (preview)

- Optimised native FSR 3.1 shader and command recording overhead; paired headless tests showed 6–9% GPU savings. One short gameplay A/B measured 2.50 to 2.01 ms median FG overhead, with no established FPS increase.
- Adaptive DLSS backend selection, correct reconstruction sizing, improved diagnostics, live graphics and opt-in WinMap support.

## [0.1.2] - 2026-12-08

### Added
- **Demon's Souls (`PPSA01341 01.007.000`) promoted to consolidated 0.1.2 backend by default:**
  - Controlled BC-250 A/B verified that the inherited `0.1.0` compatibility upscaler paused FSR 3.1 FG under memory pressure (`available_mib=5`, `0` generated frames presented), whereas the consolidated `0.1.2` core ran 2/2 clean sessions at locked **29.96 → 59.94 FPS** (`fg_pct=49.98%`, `hlx=7.03 ms`, `fg_gpu=6.86 ms`, `zswap N→Y→N`, `0` faults) with live Graphics Settings, Hardware Centre, and extended overlay together (`KYTYPS5_LEGACY_UPSCALER_BACKEND=1` preserves 0.1.0 fallback).
- **Marvel's Wolverine (`PPSA03671 01.001.005`) consolidated 0.1.2 core promotion & live Graphics Settings menu:**
  - Resolved the circular AMM↔APR cross-queue deadlock (`KYTY_AMM_APR_ORDER=0` for `PPSA03671`) that previously stalled Wolverine at 2 FPS (`504 ms`) on the consolidated core, promoting Wolverine to the consolidated `0.1.2` backend out of the box with Helix FSR 4 + FSR 3 FG (**29.99 → 59.99 FPS**, `fg_pct=50.0%`, `0` HLX failures, `0` faults), Hardware Centre, and extended overlay (`KYTYPS5_LEGACY_UPSCALER_BACKEND=1` remains available for 0.1.0 fallback).
  - Added 13 executable-fingerprinted live controls across 4 independent categories: **Lighting & Reflections** (`Ambient Occlusion`, `Screen-Space & RT Reflections`, `Ray-Traced Reflections`, `Advanced Ray Tracing`), **Atmosphere & Fog** (`Volumetric Fog`, `Atmospheric / Distance Fog`), **Post-Processing** (`Bloom`, `Depth of Field`, `Motion Blur Strength`, `Film Grain Strength`, `Chromatic Aberration`, `Vignette`), and **Display & Frame Pacing** (`Fidelity Mode Target FPS` with `60 FPS (60 Hz)` cheat conflict detection at `0x9b7c0c8`).
  - Shared `.graphics.json` persistence, runtime original capture, and last-known-working recovery across launcher and PS-button in-game menu.
- **Opt-in display vblank phase lead (`KYTY_VBLANK_LEAD_MS`, from Superkeka `aee64fc`):**
  - Aligns the fixed-rate vblank timer ahead of the host display's DRM CRTC vblank sequence when `KYTY_VBLANK_LEAD_MS > 0` is explicitly enabled.
  - Strictly opt-in (`0` ms / Off by default — zero DRM ioctls or behavioral change unless enabled) and exposed under **Developer → Presentation and frame pacing** (`Off / 1 / 2 / 4 / 6 / 8 ms`) with unit coverage in `VideoOutVrrTests`.
- **Hardware Centre (Launcher GUI & PS-button in-game menu):**
  - Truthful BC-250 telemetry (`bc250_vrm`, `k10temp`, `nct6686`, CPU `scaling_cur_freq` vs policy limits, RAM/Swap/zswap, DRM VRAM/VisVRAM/GTT) with explicit Cyan Skillfish SMU glitch sanitization (bogus `0°C` / `42V` / `356W` registers reported as `Unavailable`).
  - Read-only-by-default bounded `cyan-skillfish-governor` D-Bus integration (`com.cyanskillfish.Governor` `PerformanceMode` and `Range`) with `Allowed` clamping, automatic pre-edit snapshots, and one-click restore; falls back gracefully to read-only `config.toml` inspection when D-Bus is unavailable.
- **Extended `performanceOverlay` & opt-in 1 Hz CSV telemetry:**
  - Separate **Rendered vs Displayed FPS**, exact **p50 / p95 / p99 / worst** frametimes, VA map wait time, archive I/O wait time, measured **Helix GPU ms** (from existing `hlx_wire::Done` replies), opt-in **FrameGen Vulkan GPU timing** (`KYTY_FRAMEGEN_TIMING=1`), and opt-in local **1 Hz CSV telemetry** (`KYTY_TELEMETRY_LOG`).
- **Auto-Update & HelixSR / HLX DLSS Build GUI:**
  - SHA-256 + ELF verified AppImage updater (`updater.py` + `AppRun` relaunch handoff + Avalonia UI) with one-click rollback.
  - Guided HelixSR ZIP import and local HLX DLSS Model E setup (runs unmodified `setup/helixsr_setup.py --no-fg --no-hlx --vulkan` only after explicit NVIDIA DLSS consent; never bundles non-redistributable binaries).
- **Integrated Folder / ZAR / KYL4 Archive Converter:**
  - Supports Folder → ZAR (Zstd), Folder → KYL4 (LZ4/LZ4-HC), direct ZAR ↔ KYL4 transcode without full extraction, and archive → Folder extraction with SHA-256 + block-decode verification, cancellation cleanup, and profile/Steam shortcut migration preserving `appid`.
- **Automatic Trusted Patch Updater & Crash Diagnosis / Safe Recovery:**
  - Allowlisted trusted JSON patch fetching with Title ID, exact `contentVersion`, and `eboot.bin` SHA-256 checks, diff preview, toggle preservation, and `_Patches/.backup/` rollback.
  - Evidence-based session crash analyzer, one-click per-game **Safe Launch**, profile rollback, and redacted local crash report export.
- **BC-250 Game-Specific AutoTune, Graphics Lab & Save/Profile Tools:**
  - Trace-driven BC-250 AutoTune analyzing local `KYTY_TELEMETRY_LOG` / `frametimes.csv` traces (refuses `< 10` samples) with conservative 16 GiB unified-memory recommendations respecting per-title policies, reversible presets, and one-click revert.
  - Local **Graphics Lab** for side-by-side screenshot and frametime A/B comparison.
  - SHA-256 verified **Save Backup/Rollback** (with pre-restore safety backup) and sanitized local `.kyty-profile.json` export/import.
- **Read-only `bc250-fixes 1-6` audit in `doctor.py`:**
  - Reports `min_ttl_ms`, `compact_unevictable_allowed`, `RLIMIT_MEMLOCK`, `cyan-skillfish-governor`, and BC-250 12T/14T/16T CPU topology without modifying host configuration.

### Fixed & Changed
- **Unified single-pass upscaling pipeline & PS-menu override fix:**
  - Unified internal render resolution calculation across the Avalonia GUI (`KytyBridge.ResolveUpscalingDimensions`), `selector-relocated.sh`, startup render-preset generators (`kyty-render-preset --output`, title preset plans), and `nativeUpscaler.cpp` so every preset (`Native AA` through `Ultra Performance`) scales directly from the chosen **Upscaler output resolution** (`3840×2160`, `3200×1800`, `2560×1440`, or `1920×1080`, or `Display / window resolution` when set to Match display) into one single `Render → Output` pass (e.g., `4K Performance` = `1920×1080 → 3840×2160`, `1440p Performance` = `1280×720 → 2560×1440`).
  - Fixed `gameMenu.cpp` (`SaveMenuChoice`) so toggling Frame Generation in the PS-button menu no longer writes an unintended `"upscaler":"game"` entry into `.menu.json` that silently forced subsequent launches back to Game TAA; added an explicit amber banner and one-click **Clear in-game PS menu override** control plus a live `Render → Output` pipeline readout in the launcher UI.
  - When **Game** upscaler is selected, the chosen output resolution now configures the window size directly instead of forcing `3840×2160`.
- **ASTRO BOT (`PPSA21567`) performance regression & out-of-the-box defaults:**
  - Removed the stale `KYTY_LOD_STATS_MODE=banks` override from `selector-relocated.sh` that triggered CPU `scan_lod_banks()` on every draw/dispatch after Dec-1 `d2fca03cb`, restoring `kyty-lodhw` hardware LOD reports and lifting in-level FPS from ~25–29 FPS (`p95 64–71 ms`) to **48.7–57.3 FPS (`p95 17.7–24.0 ms`)** with zero faults.
  - Fixed ASTRO BOT fixed-4K template handling when `upscale_output=2560x1440` is selected (preventing `HLX_SERVER exit frames=0`).
  - Changed ASTRO BOT (`beta/title-defaults/PPSA21567.json`) out-of-the-box defaults to **HLX FSR 4 Quality (1440p → 4K)** with **Frame Generation Off** (stop forcing FSR 3 FG under `framegen=auto`).
- **Lazy-init 32 MiB shader patch arena (`nativeShaderPatches.cpp`):**
  - Defers allocating and pinning the 32 MiB `BindOwnBuffer` patch arena until a title actually patches a shader (`0 MiB` pinned for titles with 0 patched shaders such as ASTRO BOT; immediate 32 MiB allocation preserved for SAROS/Yōtei).
- **Dedicated PS5 Gaming Mode fixed-refresh default & VRR/FSR 3 FG coexistence:**
  - Defaulted `ps5-minimal-compositor` (Dedicated PS5 Gaming Mode) to fixed-refresh Gamescope DRM (`--adaptive-sync` is now opt-in via CLI flag or `/etc/ps5-minimal/compositor.conf` / `~/.config/KytyPS5-Beta/gaming-mode.conf`, alongside opt-in `--force-composition` and `--disable-layers`) to avoid display re-sync blanking on input events (#8).
  - Automatically pause Kyty VRR pacing (`Vrr::SetFrameGenPaused(true)`) during dynamic FSR 3.1 frame generation (`Fsr3Dynamic`) while keeping Gamescope VRR active during standard 2× FSR 3 FG so sub-30 FPS dips do not snap to 20/15 FPS fixed-60 Hz vblank cliffs; forward explicit `KYTY_VRR=0|1` overrides through `selector-relocated.sh` (#3).
  - Cached static sysfs topology and skipped raw Cyan Skillfish SMU reads (`pp_dpm_sclk`, `amdgpu` hwmon) when `fix-freq=false` in `hostStats.cpp`, and raised default `KYTY_ACM_CACHE_IDLE_S` from 30 s to 180 s (retaining the 256 MiB cap) to avoid 30-second reverb cache `munmap`/`mmap` churn.
- **AudioOut2 / DualSense speaker & ACM fixes, CrashDiagnostics exit-65 classification, and Decky metadata sync:**
  - Ported `AudioOut2PortGetState` controller-output routing (pad speaker/vibration/voice/aux), DualSense left-to-right mono speaker mirror, and ACM FFT block-0 LRU cap (#7).
  - Fixed `CrashDiagnostics.cs` to classify Kyty fatal exit-65 (`Common::DbgReport` / `std::_Exit(321)`) host exceptions and unresolved imports ahead of `missing_path` (#5).
  - Synchronized `decky-plugin/package.json` and `decky-plugin/plugin.json` versions with release metadata and added reproducible `beta/packaging/package-decky-plugin.py` (#6).
- **AutoTune ASTRO BOT fixed-4K template guard:**
  - Prevented `AutoTune` from recommending `upscale_output=2560x1440` on `PPSA21567` (ASTRO BOT's fixed render templates target 4K output).
- **Upstream Superkeka / MastaG fixes integrated:**
  - Linux 7.3 `bc250-amdgpu` patch compatibility (`bc250_signal_slots`), PlayGo missing chunk list fix, audio thread CPU isolation (`GuestRtDeviceMask`), external userptr `mlock2(..., MLOCK_ONFAULT)` (`KYTY_NATIVE_GPU_MLOCK_EXTERNAL=0` opt-out), SAROS opt-in `KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP` & `KYTY_NATIVE_GPU_ATOMIC_ALIGN` (`beta/title-defaults/PPSA07631.json`, OFF by default), MastaG `NativePatchedShaderHash` (`3ed898928`, prevents guest-read retry stalls on patched shaders in `nativeUpscaler`), Superkeka `#60` AVX2+FMA FFT/MAC acceleration for ACM convolution reverb + `AcmPages` mmap & 180 s idle sweep, and ZArchive fast-KYL4 integer-overflow guard.

## [0.1.1] - 2026-12-06

### Added
- **Per-game zswap shrinker control (`Auto` / `Enabled` / `Disabled`):**
  - Persistent per-game launcher setting with live host and helper status reporting in the UI and `--doctor --json`.
  - Narrowly scoped, opt-in privileged helper (`kyty-zswap-helper`) and lease client (`kyty-zswap-lease`) installed via `--install-zswap-helper` and removed via `--uninstall-zswap-helper`.
  - Global lease management across GUI, Steam, and direct launch paths with exact previous-value restoration on normal exit, crash, failed launch, or helper restart; graceful fallback when zswap or the helper is unavailable.
  - Default `Auto` policy enables the shrinker for Ghost of Yōtei (`PPSA26344`) and Demon's Souls (`PPSA01341`), disables it for PPSA38500 (`PPSA38500`), and leaves the host policy unchanged for other titles.
- **Developer settings controls and kernel capability probes:**
  - Exposed CPU scheduling (`KYTY_THREAD_LAYOUT`, opt-in `KYTY_THREAD_RT`), AMM deferred VA sync batching (`KYTY_AMM_VA_BATCH`, `KYTY_AMM_U1`), GPU memory management (`KYTY_AMM_DEMOTE`, `KYTY_AMM_RESIDENT_PACK`, `KYTY_NATIVE_GPU_KEPT_REMAP`), and per-title PlayGo (`playgo`) in Developer Settings.
  - Added live **Huge PDE remainder (patch 0040/0039)** and **Zswap shrinker** rows to the Developer Kernel Capabilities view.
- **Bundled executable-verified cheats and patches:**
  - Included version- and SHA-256-verified cheat files (all entries initially off) for Demon's Souls (8), Marvel's Wolverine (12), ASTRO BOT (7), Ghost of Yōtei (11), and PPSA38500 (48, incorporating 12 additional verified entries from VI-Patch 1.9.4 with symmetric conflict metadata).
  - Non-destructive update merging preserves user toggles/custom entries and backs up previous files to `_Patches/.backup`.
- **Diagnostic and archive improvements:**
  - `KYTY_LOG_OPEN` APR resolution, `stat`, and `ENOENT` diagnostics (from Superkeka `#53`).
  - Pure-Python `_lz4_block` fallback alongside fast `liblz4` in `tools/upscaler-scan/kyty_upscaler_scan/gamefs.py` for KYL4 (`.lz4.zar`) archive metadata reading (from MastaG `ff208a4`).

### Changed
- **Faster HelixSR hand-off and wider consolidated backend coverage:**
  - Early release and early start overlap GPU work with the optional MIT `hlx_server` helper (`KYTYPS5_HLX_EARLY=0` disables both).
  - ASTRO BOT and Ghost of Yōtei now run HelixSR and native FSR 3.1 frame generation on the consolidated backend (`KYTYPS5_LEGACY_UPSCALER_BACKEND=1` restores 0.1.0 routing). Demon's Souls and Marvel's Wolverine keep their 0.1.0 compatibility backend defaults.
- **AMM GTT reclamation and deferred VA sync batching (Superkeka `#61` + telemetry fix):**
  - Unused 16 MiB automatic (AMM) GTT blocks are reclaimed back to sparse memfd holes under memory pressure, with resident packing and host RAM bounds.
  - Consecutive AMM map records coalesce under fail-closed 2000 ms deferred DRM timeline syncobj waits (`KYTY_AMM_VA_BATCH=1` default, `KYTY_AMM_U1=1` selectable, K2 off).
  - Fixed `KYTY_AMM_STATS` telemetry counter bypass in the `KYTY_AMM_VA_BATCH` path so real page-table wait, flush, and batch metrics are reported accurately.
- **Automatic kernel huge-PDE detection with old-kernel fallback (MastaG `83ea9ef` + `0a77a67`):**
  - Kept-part remap on split 2 MiB entries stays enabled on older kernels and is skipped automatically only when `/sys/module/amdgpu/parameters/bc250_prt_remainder_huge` is `Y`; explicit `KYTY_NATIVE_GPU_KEPT_REMAP=1|0` overrides are preserved.
- **PS5 CPU thread layout with opt-in real-time priorities (Superkeka `68b5d8f` / `e150394` / `611075a`):**
  - 16-CPU (`0-15`) host guard prevents invalid affinities on non-16-CPU hosts.
  - `KYTY_THREAD_LAYOUT=1` enabled by default; `KYTY_THREAD_RT=0` (opt-in `=1`) based on measured frame-time, page-table wait, and GPU watchdog stability wins without requiring `ksoftirqd` FIFO 99 elevation.
- **ACM audio and multichannel stereo fold-down (MastaG `b80e0b8` / `7a9d909` + Superkeka `23f827df` / `d61859794`):**
  - Title-made ACM spectral filter decoding with record-time descriptor snapshots and bounded LRU caches (`max=256` on histories/filters/title-filters) plus eviction diagnostics.
  - Fixed an upstream address-reuse misclassification bug in `g_acm_fft_slots` by tagging slots with `(block_size, acm_block_tag)` and a 1024-entry LRU cap.
  - Multichannel-to-stereo ITU-R BS.775 fold-down keeping fronts intact (`KYTY_AUDIO_CHANNELS=2|6|8` override).
- **Upstream stability fixes:**
  - Gamepad remap no longer closes the game; eliminated 1-second SDL pad stalls; PS5 save-data sync export; POSIX `rename` export; startup CPU-time limit lift; built-in upscaler profile scoping; `KYTY_PLAYGO_HACK=1` support; ASTRO BOT elapsed-time fix; PPSA38500 focus/slow-motion `keep_taa_flag`.

## [0.1.0] - 2026-12-03

- Initial portable BC-250 release with consolidated parallel Zstd/KYL4 archive reader, controller-first Avalonia launcher, per-game graphics settings, native FSR 3.1 frame generation with version-checked corrections, optional HelixSR import/setup, and offline contributor tributes.
