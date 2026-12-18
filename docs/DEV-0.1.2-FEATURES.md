# KytyPS5 Native BC-250 — `0.1.2` Development Features & Architecture

Branch: `dev/0.1.2-20261207` (branched from `v0.1.1` / `63ed5a765`).
Status: `0.1.2` release build (AppImage & TAR staged cleanly; `v0.1.1` kept on disk for instant rollback).

---

## 1. Upstream Fixes Integrated (since `v0.1.1`)
* **Linux 7.3 `bc250-amdgpu` compatibility** (`superkeka` PR #64 `d07b5ec99`, `c6f6b3ab6`): kernel-version-aware `bc250_signal_slots()` in `tools/bc250-amdgpu/bc250-amdgpu.patch`.
* **PlayGo missing chunk list fix** (`mastag` `8145f2865`): exposes all chunks when `sce_sys/playgo-chunk.dat` is absent.
* **Audio thread CPU isolation** (`superkeka` `4c1c07ce6`): keeps audio device threads off CPUs exclusively owned by a single pinned title thread (`GuestRtDeviceMask`).
* **External userptr memory locking** (`mastag` `23498e548`): `mlock2(..., MLOCK_ONFAULT)` + `MADV_NOHUGEPAGE` (`KYTY_NATIVE_GPU_MLOCK_EXTERNAL=0` opt-out) to stop compaction-triggered KFD queue eviction deadlocks.
* **Always-valid 32 MiB shader patch arena & opt-in atomic align** (`mastag` `94964b926`, `460102d60`): `GemBacking::BindOwnBuffer` adapted to `v0.1.1` signatures.
* **Opt-in KFD map flush & SAROS title defaults** (`mastag` `269ddcb8e..bce8746fe`): `KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP` and `KYTY_NATIVE_GPU_ATOMIC_ALIGN` **OFF by default**, enabled solely for SAROS via `beta/title-defaults/PPSA07631.json` with nested `"env"` support in `KytyBridge.cs`.
* **ACM reverb cache pruning & `AcmPages` mmap** (`mastag` `b11255381`, `a9e567690`): idle/MiB sweep + `mmap` backing while retaining our `g_acm_fft_slots` `(block_size, acm_block_tag)` fix.
* **ZArchive fast-KYL4 hardening**: restored `OffsetInfo::IsWithinValidRange` integer-overflow guard (`offset <= fileSize && size <= fileSize - offset`) in `3rdparty/patches/zarchive-fast-kyl4.patch`.
* **BC-250 12T / 14T / 16T variant support**: preserves Superkeka `HostCpus` safety guard (non-16T hosts disable 16T pinning and `KYTY_THREAD_RT` automatically; MastaG PR #12 `50f8e9495` audited and superseded cleanly without single-CPU collapse).

---

## 2. Auto-Update & HelixSR / HLX DLSS Build GUI
* **Backend**: `beta/packaging/updater.py` (pure Python stdlib, JSON-Lines progress streaming), wired into `AppRun` (`--check-updates`, `--update`, `--update-helix`, `"action": "relaunch"` handoff), `UpdateService.cs`, and `ConsoleWindow.Updates.cs`.
* **KytyPS5 updates**: SHA-256 + ELF verified AppImage download, atomic swap (direct AppImage or symlink), one-click rollback, and seamless `AppRun` relaunch.
* **HelixSR updates & local HLX DLSS (Model E) build**: downloads & SHA-256 verifies official `lonewolf0622/HelixSR` ZIPs, installs HLX FSR 4 + official license notices, inspects `helixsr.dll` Vulkan/DX12 shader packs, auto-discovers Proton Wine 11, and runs **unmodified** `setup/helixsr_setup.py --no-fg --no-hlx --vulkan` locally only after explicit NVIDIA DLSS 310.7.0 consent (or user-provided local `nvngx_dlss.dll`).

---

## 3. Hardware Centre & `cyan-skillfish-governor` Integration
* **Accessible from both**:
  * Launcher GUI: `Settings → Hardware Centre` and `Control centre → Hardware Centre` (`HardwareCentre.cs`, `ConsoleWindow.Hardware.cs`).
  * PS-button in-game menu: `Hardware Centre` (`Page::Hardware` in `src/graphics/presentation/gameMenu.cpp`).
* **Truthful BC-250 telemetry**:
  * Distinguishes CPU actual clocks (`scaling_cur_freq`) vs requested limits (`scaling_min_freq`..`scaling_max_freq`, `bios_limit`).
  * Uses real `bc250_vrm` (`VIN`, CPU/GPU voltage/current/power/VRM temps), `k10temp` (`Tctl`), and `nct6686` active fan RPMs.
  * Explicitly marks Cyan Skillfish raw SMU register glitches (`amdgpu` `temp1_input=0`, `in0=42V`, `power=356W`, noisy `freq1_input`/`pp_dpm_sclk` when `fix-freq=false`) as **`Unavailable`** rather than showing bogus numbers.
  * Reports RAM, Swap, `zswap` parameters, DRM VRAM/VisVRAM/GTT, throttling evidence, Kernel/Mesa/KFD capabilities, and read-only `bc250-fixes 1-6` doctor checks.
* **`cyan-skillfish-governor` D-Bus API (`com.cyanskillfish.Governor`)**:
  * Uses documented unprivileged `PerformanceMode` & `Range` interfaces via `busctl`/`dbus-send` (never invokes `TestMode`, `sudo`, voltage/OC, or firmware writes).
  * Distinguishes **`Allowed`** (`/Range/Allowed`), **`Initial`** (`/Range/Initial`), and **`Current`** (`/Range/Current`).
  * **Read-only by default**: writes require explicit user unlock (`HardwarePreferences.AllowGovernorControl`), strict clamping inside `Allowed` bounds, automatic pre-edit snapshot for **Restore Previous**, and one-click **Restore Initial Defaults**.
  * Gracefully falls back to read-only `config.toml` inspection when the D-Bus service is unreachable.

---

## 4. Extended `performanceOverlay` & Opt-In Telemetry
* Implemented in `src/graphics/presentation/performanceOverlay.{h,cpp}`, `src/common/hostStats.{h,cpp}`, `src/common/debugCounters.h`, `swapchain.cpp`, `frameGen.cpp`, `nativeUpscaler.cpp`, `archive.cpp`, `gemBacking.h`.
* **Rendered vs Displayed FPS**: tracks guest flips separately from swapchain real + generated frames (`Ren X / Disp Y FPS (Z% FG)`).
* **Frametime percentiles & graph**: computes exact **p50 / p95 / p99** and worst frametime alongside the 120-frame bar graph.
* **Measured GPU & wait metrics**:
  * VA map wait time (`Counter::VaWaits`, `Counter::VaWaitNs`) and archive streaming I/O (`Counter::ArchiveIoReads`, `Counter::ArchiveIoNs`).
  * Measured **Helix GPU time** from existing `hlx_wire::Done` replies (zero extra GPU queries).
  * Opt-in measured **FrameGen Vulkan GPU time** (`KYTY_FRAMEGEN_TIMING=1` via existing `vk::QueryPool` in `frameGen.cpp`; never invented when off).
  * Opt-in **1 Hz CSV session telemetry** (`KYTY_TELEMETRY_LOG` or PS-menu toggle, saved locally only).
* **Measured hot-path overhead (`performance_overlay_tests`)**: Overlay OFF = ~14 ns/frame vs ON = ~217 ns/frame (zero work when disabled).

---

## 5. Integrated Archive Converter (Folder / ZAR / KYL4)
* Implemented in `ArchiveConverter.cs`, `ConsoleWindow.Converter.cs`, `ArchiveConverterVerification.cs`.
* Supports **Folder → ZAR (Zstd)**, **Folder → KYL4 (LZ4 / LZ4-HC)**, **direct ZAR ↔ KYL4 block transcode** (zero full-game disk extraction), and **ZAR/KYL4 → Folder** extraction.
* Features pre-flight free-space checks, bounded CPU thread limit, live progress/speed, clean cancellation with temp cleanup, full SHA-256 + block-decode + `eboot.bin` post-write verification, atomic final rename, original preserved by default, and automatic migration of per-game profiles, `.menu.json`, `.graphics.json`, launcher preferences, and matching Decky/Steam `shortcuts.vdf` paths while **preserving Steam `appid`**.
* **Legal notice**: For user-owned legal dumps only; no game data is bundled or fetched.

---

## 6. Automatic Patch Updater & Crash Diagnosis / Safe Recovery
* **Patch Updater** (`PatchUpdater.cs`, `ConsoleWindow.PatchesAndRecovery.cs`):
  * Allowlisted trusted text/JSON sources only (`TeeKay87/HEN-Cheats-Collection`, `KytyPS5-Modules`). Never downloads copyrighted game binaries.
  * Strict Title ID + exact `contentVersion` + optional `verified_executable_sha256` (`eboot.bin`) validation.
  * Previews full provenance (source, URL, credits, patch SHA-256) and mod diff; installs new mods **disabled by default**, preserves existing user toggles and custom mods, and writes timestamped rollback backups in `_Patches/.backup/`.
* **Crash Diagnosis & Safe Recovery** (`CrashDiagnostics.cs`):
  * Evidence-based analysis of session logs, `gpu-fault.txt`, `hlx_server-*.log`, and exit codes (`70` GPU watch/VM fault, `137` OOM, `65`/`127` missing path/archive, `78` backend mismatch, `139` host exception, KFD/Helix init failures). Quotes exact matched lines only.
  * One-click **Per-game Safe Launch** (single-shot clean launch with `upscaler=game`, `framegen=off`, no patches/graphics/KFD overrides — leaves saved profile untouched).
  * Profile snapshot & rollback, plus **opt-in local redacted crash report export** (strips `$HOME`, username, and game paths; never uploads).

---

## 7. Read-Only `bc250-fixes 1-6` Doctor & Experimental `exp/superkeka-aee64fc-20261207` Evaluation
* `beta/packaging/doctor.py` now checks (strictly read-only, never modifies system policy):
  * `/sys/kernel/mm/lru_gen/min_ttl_ms` (recommends `0`)
  * `/proc/sys/vm/compact_unevictable_allowed` (recommends `0`)
  * `RLIMIT_MEMLOCK` (recommends `>= 64 MiB` hard limit)
  * `bc250-ksoftirqd-rt.service` (informational if `KYTY_THREAD_RT=1`)
  * `cyan-skillfish-governor` D-Bus/config status and BC-250 `12T`/`14T`/`16T` CPU variant.
* **Opt-in display vblank phase lead (`KYTY_VBLANK_LEAD_MS`)**: Ported Superkeka `aee64fc` (`src/graphics/presentation/displayVblank.{h,cpp}`, `videoOut.cpp`, `VideoOutVrrTests.cpp`) strictly behind an opt-in flag (**default `0.0` ms / Off** — zero DRM ioctls or behavioral change when unset) and exposed in Developer Settings (`Off / 1 / 2 / 4 / 6 / 8 ms`). The flip-ahead/pre-draw parts of `exp/superkeka-aee64fc-20261207` (`5163fbeb8` + `aee64fcbd`) remain excluded from `0.1.2` to protect HelixSR early-guide and FSR 3 FG ordering.

---

## 8. BC-250 Game-Specific AutoTune, Graphics Lab & Save/Profile Tools
* **BC-250 Game-Specific AutoTune** (`AutoTune.cs`, `ConsoleWindow.Lab.cs`, `AutoTuneAndLabVerification.cs`):
  * Consumes measured local `KYTY_TELEMETRY_LOG` CSV and/or `frametimes.csv` traces (strictly refuses to recommend changes with `< 10` samples — never invents metrics or touches clocks/governor/sysctls).
  * Applies conservative 16 GiB BC-250 unified memory thresholds (GTT >= 12.8 / 13.3 GiB, memory PSI stall >= 5%, VA wait >= 25 ms/s, Helix GPU pass >= 3.5 ms) while strictly respecting verified per-title policies (e.g., never enables zswap shrinker for GTA VI `PPSA38500`).
  * Offers reversible per-game **Fidelity**, **Balanced**, and **Performance** presets with pre-apply diff preview, automatic profile snapshot before any change, and one-click **Revert AutoTune**.
* **Graphics Lab (Screenshot & Frametime A/B Comparison)** (`GraphicsLab.cs`, `ConsoleWindow.Lab.cs`):
  * Local-only run archive under `$KYTYPS5_STATE_ROOT/graphics-lab/<TitleId>/` with single-shot opt-in telemetry capture launch (`KYTY_TELEMETRY_LOG` + `KYTY_FRAME_TIMES` + `run-meta.json`).
  * Side-by-side / A / B toggle screenshot viewer alongside exact signed deltas for rendered/displayed FPS, p50/p95/p99/worst frametimes, peak GTT/VRAM/RAM, PSI stall, Helix/FG GPU ms, VA waits, and settings diff.
* **Save Backup/Rollback & Sanitized Local Profile Share** (`SaveAndProfileTools.cs`):
  * SHA-256 verified zip snapshots of `_SaveData/<TitleId>` with automatic `pre-restore` safety backup.
  * Sanitized `.kyty-profile.json` export/import stripping personal/game paths, validating Title ID + Version, backing up current profile before import, local file only (never uploaded).
* **Known environment limitations**:
  * In sandboxed/non-D-Bus environments, `cyan-skillfish-governor` falls back gracefully to read-only `config.toml`; live D-Bus writes must be exercised on the real BC-250 user session with explicit unlock.
  * Fan control via `nct6686` is root-owned on standard Linux and intentionally remains read-only (no blanket `sudo`).
  * Live BC-250 GPU clock (`amdgpu/freq1_input`) is noisy when `fix-freq = false` in `cyan-skillfish-governor-smu/config.toml`; Hardware Centre and `performanceOverlay` truthfully display `Unavailable (SMU)` unless reliable.

---

## 9. ASTRO BOT Performance Fix & Lazy Shader Patch Arena
* Removed the stale `KYTY_LOD_STATS_MODE=banks` override from `beta/packaging/selector-relocated.sh` that triggered CPU `scan_lod_banks()` starvation after commit `d2fca03cb`, restoring `kyty-lodhw` hardware LOD reports and lifting in-level FPS from `25.8–29.0 FPS (p95 64–71 ms)` to **`48.7–57.3 FPS (p95 17.7–24.0 ms)`** with 0 GPU faults.
* Cleared conflicting `KYTY_UPSCALE_OUTPUT=1440` overrides when ASTRO BOT's fixed-4K render templates are active and stopped forcing `up_fg=fsr3` under `framegen=auto`. Updated `beta/title-defaults/PPSA21567.json` to **HLX FSR 4 Quality (1440p → 4K)** with **Frame Generation Off**.
* Converted `ArenaInit(gem)` in `src/graphics/native_gpu/nativeShaderPatches.cpp` to lazy `std::call_once` initialization so titles with 0 patched shaders pin `0 MiB` while SAROS/Yōtei retain the full 32 MiB always-valid arena.

---

## 10. Marvel's Wolverine (`PPSA03671 01.001.005`) Consolidated Core Promotion & Live Graphics Settings Menu
* Resolved the AMM↔APR cross-queue circular deadlock (`amm: mapper record ... held over 1 s by APR submit ...`) that previously caused Wolverine to stall at 2 FPS (`504 ms`) on the consolidated core by exporting `KYTY_AMM_APR_ORDER=0` for `PPSA03671` in `selector-relocated.sh` (preserving explicit user overrides) and promoting `PPSA03671` onto the consolidated `0.1.2` backend by default (`KYTYPS5_LEGACY_UPSCALER_BACKEND=1` preserves 0.1.0 fallback). Verified live at ~49.4 FPS with HLX FSR 4 + FSR 3 FG (`301/301` frames, `0` failures, `0` faults).
* Implemented `namespace Wolverine` in `src/loader/graphicsSettings.cpp` and `BuildWolverineProfile()` in `GameGraphicsSettings.cs` with 9 immutable `.text` executable fingerprints (`sha256: 3f15c99ec93aaf827b2d0338ee730400be12ebc7c20ebfe76773597d015f5497`).
* Exposes 13 verified live renderer controls across 4 independent categories: **Lighting & Reflections** (`ambient_occlusion`, `reflections`, `rt_reflections`, `rt_advanced`), **Atmosphere & Fog** (`volumetric_fog`, `atmospheric_fog`), **Post-Processing** (`bloom`, `depth_of_field`, `motion_blur_strength`, `film_grain_strength`, `chromatic_aberration`, `vignette`), and **Display & Frame Pacing** (`fidelity_fps_target` at `0x9b7c0c8` with `60 FPS (60 Hz) (zer0day)` cheat conflict detection). Verified `13/13` apply/hold/exact-restore live alongside Helix FSR 4 + FSR 3 FG.

---

## 11. Demon's Souls Promotion & GitHub Issue Fixes (#3, #5, #6, #7, #8)
* **Demon's Souls (`PPSA01341 01.007.000`) promoted to consolidated `0.1.2` core by default:** Controlled BC-250 A/B showed inherited 0.1.0 compatibility (`kyty_emulator_launcher_taa_fg`) paused FSR 3 FG under memory pressure (`available_mib=5`, `0` generated frames presented), whereas consolidated `0.1.2` ran 2/2 consecutive boots at locked `29.96 → 59.94 FPS` (`fg_pct=49.98%`, `hlx=7.03 ms`, `fg_gpu=6.86 ms`, `zswap N→Y→N`, `0` faults) with live Graphics Settings, Hardware Centre, and extended overlay together (`KYTYPS5_LEGACY_UPSCALER_BACKEND=1` preserves 0.1.0 fallback).
* **Dedicated PS5 Gaming Mode fixed-refresh DRM default (#8):** `ps5-minimal-compositor` and `install-system.py` no longer force `--adaptive-sync` unconditionally; `--adaptive-sync`, `--force-composition`, and `--disable-layers` are opt-in via flags or `/etc/ps5-minimal/compositor.conf` / `~/.config/KytyPS5-Beta/gaming-mode.conf`.
* **VRR / Native FSR 3 FG coexistence (#3):** `Vrr::SetFrameGenPaused(bool)` pauses VRR pacing automatically while native FSR 3 FG is active (`PresentThread`), and `selector-relocated.sh` forwards explicit `KYTY_VRR=0|1` overrides.
* **AudioOut2 / DualSense speaker & ACM FFT fix (#7):** `AudioOut2PortGetState` controller-output routing (`4` / `0x40` / `0x80`), DualSense left-to-right mono speaker mirror, and ACM FFT block-0 LRU cap.
* **CrashDiagnostics exit-65 classification (#5):** Classifies Kyty `Common::DbgReport` (`std::_Exit(321)` → `65`) host exceptions and unresolved imports ahead of `missing_path`.
* **Decky plugin version sync (#6):** Aligned `decky-plugin/package.json` and `decky-plugin/plugin.json` to `0.1.2` and added `beta/packaging/package-decky-plugin.py` (frozen-lockfile pnpm build + ZIP verifier).
