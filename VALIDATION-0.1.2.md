# KytyPS5 Native BC-250 0.1.2 — Validation Report

- **Target version:** `0.1.2` (pre-release candidate, branch `dev/0.1.2-20261207`)
- **Validation host:** AMD BC-250 (`GFX1013`, 16 GB unified RAM: 512 MiB VRAM / 14 GiB GTT), CachyOS kernel `7.3.7-2.481-cachyos-bc250`, DisplayPort SKG H27T27 monitor (`2560x1440` / 4K modes)
- **Safety discipline:** All live runs executed in isolated temporary XDG/HOME directories using copied saves. Host governor range (`500..2230 MHz`), firmware, kernel sysctls, user configs/saves, and installed `0.1.1` / `0.1.2` AppImages were never altered; graceful `SIGINT` shutdown was used for every run and kernel journal faults were audited separately for in-game vs shutdown windows.

---

## 1. Component Provenance & Truthful ABI Floor

`BUILD-MANIFEST.json` separates **rebuilt `0.1.2` binaries** from **inherited `0.1.1` compatibility/reference binaries**. No inherited binary is claimed as rebuilt.

### Rebuilt in `0.1.2` (from committed source)

| Component | Build Method | Max GLIBC | SHA-256 |
| --- | --- | --- | --- |
| `emulator/kyty_emulator_native` (and `kyty_emulator_gta_vi`) | Clang + Ninja, `KYTY_ZARCHIVE_LZ4=ON`, `KYTY_ZARCHIVE_FAST=ON`, `KYTY_PORTABLE_LIBM=ON` | `GLIBC_2.38` | `d7eabe5c95df70ac9018c4e6fb807db39d19fbe9176c83d0b41930c8b7a04573` |
| `emulator/kyty_emulator_archive_compat` | Clang + Ninja, `KYTY_ZARCHIVE_LZ4=ON`, `KYTY_ZARCHIVE_FAST=OFF`, `KYTY_PORTABLE_LIBM=ON` | `GLIBC_2.38` | `9c9af7d2d63b3f1fa8ce06196a0a50e5fc15fa0715b386d2ee24786fceba42c7` |
| `launcher/KytyPS5` | .NET 10 SDK (`-c Release -r linux-x64 -p:SelfContained=false`) | `GLIBC_2.16` | `aa7a242c9e48712e19d3ef2574b8f409e90d773ffb2c9624ec8203e228c37d67` |
| `launcher/KytyPS5.dll` | .NET 10 SDK (0 warnings, 0 errors) | Managed IL | `2a31bef56f92baeaddedf04d3a23d3754e664377f260d30d69483823d502f48c` |
| `KytyPS5-Native-BC-250-0.1.2-Decky.zip` | `pnpm v10.34.9 install --frozen-lockfile` + Rollup build via `beta/packaging/package-decky-plugin.py` | JS bundle | `d0f6d5ff54818be350fd2ba354dca4d7ffa2a9a23fd8e014b7895d78a79228b1` |
| Packaging, session, doctor, updater scripts | Staged verbatim from git HEAD (`AppRun`, `selector-relocated.sh`, `install-system.py`, `system/session/*`, `doctor.py`, `updater.py`, `prepare-runtime.py`) | Script | Verified via `FILES.sha256` |

### Inherited Unchanged from `0.1.1` AppDir

| Component Group | SHA-256 | Provenance Note |
| --- | --- | --- |
| `kyty_emulator_auto_upscaler` / `astro` / `launcher_taa_fg` / `native_upscaler` / `upscaling` | `ce11e3343764e353...` | Inherited unchanged from `0.1.1` / Beta 16 AppDir (pre-Nov-26 build; lacks `yu17wG8L5FI`; opt-in rollback via `KYTYPS5_LEGACY_UPSCALER_BACKEND=1` only) |
| `kyty_emulator_fast` / `fast_guard` / `audio` / `guard` | `2328fcf5...` / `69bf77de...` / `8523b837...` | Inherited unchanged from `0.1.1` / Beta 11 compatibility routes |
| `kyty_emulator_mastag_reference` / `superkeka-dev_reference` | `2c5b466a...` / `2cf92da6...` | Inherited unchanged reference executables |
| `hlx_server.exe.so`, `kyty-lodhw`, `kyty-zswap-helper`, `kyty-zswap-lease`, bundled `.NET 10` / `Python 3.14` / `FFmpeg` / `MAKO 4.6.0` | Recorded verbatim in `BUILD-MANIFEST.json` | Inherited unchanged from verified `0.1.1` AppDir |

### ELF ABI Audit (`ELF-ABI.json`)

- **Rebuilt consolidated cores:** `max GLIBC_2.38`, zero absolute `RPATH`/`RUNPATH` or hardcoded host paths.
- **Complete AppImage / TAR floor:** `GLIBC_2.44`, `GLIBCXX_3.4.35`, `CXXABI_1.3.13` (driven by inherited compatibility/reference executables and bundled runtime libraries; recorded truthfully in `BUILD-MANIFEST.json` and `ELF-ABI.json`).

---

## 2. Automated Unit, Self-Test, Packaging & UI Verification

| Suite | Result | Notes |
| --- | --- | --- |
| Launcher `--verify` | **277 / 277 PASS** (`130` native settings retained) | Includes unified single-pass `Render → Output` upscaling calculations (`4K/1800p/1440p/1080p/display`), `.menu.json` override inspection/clearing, Game-native output window sizing, Wolverine 13-setting live graphics profile, opt-in `KYTY_VBLANK_LEAD_MS`, `CrashDiagnostics` exit-65 guest fault/unresolved import classification, `AutoTune` ASTRO BOT fixed-4K template guard, `ArchiveConverter`, `PatchUpdater`, `HardwareCentre`, `GraphicsLab`, `SaveBackup` |
| Startup render-preset matrices (`kyty-render-preset` & `gta-render-preset.py`) | **48 / 48 PASS** | Verified all 24 `(2160p/1800p/1440p/1080p × 6 presets)` output-relative render resolutions for both Demon's Souls (`PPSA01341`) and `PPSA38500`, matching `nativeUpscaler.cpp:PresetLevelFor()` and `KytyBridge.ResolveUpscalingDimensions()` pixel-for-pixel |
| Packaging route & leak check (`check-package.py`) | **PASS (0 failures)** | Verifies every selector route (Demon's Souls & Wolverine consolidated by default + `KYTYPS5_LEGACY_UPSCALER_BACKEND=1` fallback, explicit `KYTY_VRR=0` pass-through, ASTRO BOT 4K guard, HDR/Labwc/Gamescope routes), zero host home-directory path leaks, complete `FILES.sha256` coverage |
| C++ `video_out_vrr_tests` | **PASS** | VRR pacing, opt-in `KYTY_VBLANK_LEAD_MS`, and `Vrr::SetFrameGenPaused(bool)` (pauses VRR only for `Fsr3Dynamic`, keeping Gamescope VRR active during standard 2× FSR 3 FG) |
| C++ `performance_overlay_tests` | **PASS** | Overhead: `OFF = 6.2 ns/frame`, `ON = 113.4 ns/frame`; cached sysfs topology + skips raw Cyan Skillfish SMU polling (`gpu_clk=N/A(SMU)`) |
| C++ `archive_file_tests` | **PASS** | Standard ZArchive (Zstd) + KYL4 (LZ4) parallel and serial readers, corrupt-data handling, overflow guard |
| C++ `acm_conv_reverb_tests` | **PASS** | 7/7 cases with Superkeka `#60` AVX2+FMA FFT/MAC butterflies up to 70 blocks (worst error `5.04e-06`), FFT block-0 LRU cap, and 180 s idle sweep |
| C++ `audio_out2_port_tests` | **PASS** | `AudioOut2PortGetState` controller-output routing (`4` pad speaker/vibration, `0x40` voice/personal, `0x80` aux) |
| C++ `native_gpu_pm4_translator_tests` | **PASS** | Full PM4 translation, labels, barriers, DCC copy, and shadowing checks |
| Python `test_doctor.py` + `test_updater.py` | **5 / 5 PASS** | Read-only `bc250-fixes 1-6` audit; AppImage/symlink update & rollback; HelixSR/DLSS consent & rollback |
| Isolated headless Gamescope (`ps5-minimal-compositor`) | **PASS** | Verified default fixed-refresh DRM (`GAMESCOPE_VRR_ENABLED=0`) vs opt-in `--adaptive-sync` (`GAMESCOPE_VRR_ENABLED=1`) plus `--install-gaming-mode --dry-run` (17 files, `system_changed=False`) |
| Decky plugin build & ZIP verifier | **PASS** | `pnpm v10.34.9 install --frozen-lockfile` (`Lockfile is up to date`) + Rollup build (`dist/index.js = 54,429 B`), `plugin.json` + `package.json` synchronized to `0.1.2` |
| Isolated seeded Avalonia GUI smoke | **122 / 122 PASS** | 9 captured UI views verified with synthetic library fixtures (Dashboard, Library, Settings, Graphics Settings, Hardware Centre, AutoTune/Graphics Lab, Converter, Updater, Recovery) |

---

## 3. Fresh Install, Updater/Rollback & 500 MiB Archive Integrity

### Fresh Config Installation (Blank Isolated XDG/HOME)
- `AppRun --version` reported `0.1.2`.
- `AppRun --list-games` cleanly bootstrapped `_SaveData`, `_Patches`, and `profiles`.
- `AppRun --verify` passed, `AppRun --doctor --json` returned `ok=True` with read-only `bc250_fixes` report.
- `--install-gaming-mode --dry-run` (`17` files including `/etc/ps5-minimal/compositor.conf`) and `--install-zswap-helper --dry-run` (`2` files) both reported `system_changed=False`.

### Updater Real Metadata & Simulated Rollback
- Real `updater.py --json check` against `dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-`: parsed latest public release `v0.1.1` (`asset_sha256: 5e026e49...`) and HelixSR `3.4.1` (`31ab3fce...`), reported `update_available: False` when running `0.1.2` (no downgrade), `errors: []`.
- Isolated symlink update (`0.1.1 → 0.1.2`) and `rollback-kyty` (`0.1.2 → 0.1.1`) against a local HTTP server both succeeded (`ok=True`), verified exact SHA-256 digests, and preserved the original AppImage intact.

### 500 MiB `ArchiveConverter` Round-Trip Integrity (`41.58 GiB` Free Disk Headroom)
Original folder (`500.03 MiB`, 5 files) was never modified or deleted:

| Stage | Input → Output Size | Duration | Verified | SHA-256 / Parity |
| --- | --- | --- | --- | --- |
| `Folder → ZAR (Zstd)` | `500.03 MiB → 260.20 MiB` | `1.83 s` | `True` | `4c1592d68a26a3e1...` |
| `ZAR → KYL4 (LZ4)` direct transcode | `260.20 MiB → 261.11 MiB` | `1.34 s` | `True` | `0bf7e725391a9196...` |
| `KYL4 → ZAR (Zstd)` round-trip | `261.11 MiB → 260.20 MiB` | `1.44 s` | `True` | `4c1592d68a26a3e1...` (bit-identical to initial ZAR) |
| `KYL4 → Folder` extraction | `261.11 MiB → 500.03 MiB` | `0.47 s` | `True` | `5 / 5` files exact SHA-256 match to untouched original |
| Core `--zar-cat` read check | `sce_sys/param.json` | — | `True` | Byte-identical output from both ZAR and KYL4 |

---

## 4. BC-250 Actual vs Requested GPU Clocks & Trusted Sensor Audit

Audited live on the BC-250 host without modifying clocks, governor settings, or firmware (`governor_current_range = 500..2230 MHz` throughout):

| State | `amdgpu` SMU (Known Broken when `fix-freq=false`) | Trusted `bc250_vrm` / `k10temp` / `nct6686` / `cpufreq` | Telemetry `gpu_mhz` Column |
| --- | --- | --- | --- |
| **Idle** (`gpu_busy=0%`) | `pp_dpm_sclk = 3882 MHz`, `freq1 = 3882 MHz`, `in0 = 34.475 V`, `temp1 = 0°C` | `bc250_vrm`: GPU `697 mV` (500 MHz safe point), `5.44 W`, VRM `42°C`; `k10temp = 31.1°C`; `nct6686` pump `2108 RPM`; CPU mean `1107 MHz` | Suppressed (`Unavailable`) |
| **Load — Ghost of Yōtei** (`gpu_busy=53%`) | `pp_dpm_sclk = 10588 MHz`, `freq1 = 116 MHz`, `in0 = 88.8 V`, `power1 = 1741 W`, `temp1 = 0°C` | `bc250_vrm`: GPU `1021 mV`, `120.2 A`, `141.2 W`, VRM `73°C`; `k10temp = 50.9°C`; `nct6686` pump `2580 RPM`; CPU mean `3830 MHz` | `0` bogus rows emitted (`gpu_mhz_reported_count=0`) |
| **Load — ASTRO BOT** (`gpu_busy=100%`) | `pp_dpm_sclk = 21882 MHz`, `freq1 = 407 MHz`, `in0 = 238.4 V`, `temp1 = 0°C` | `bc250_vrm`: GPU `1016 mV` (~2150–2200 MHz safe point), `163.6 A`, `83–184 W`, VRM `91°C`; `k10temp = 55.0°C`; `nct6686` pump `2977 RPM`; CPU mean `3842.5 MHz` | `0` bogus rows emitted (`gpu_mhz_reported_count=0`) |

Across all 5 live telemetry CSVs (`gpu_mhz_reported_count == 0`), `HostStats` and `HardwareCentre` truthfully suppressed corrupted Cyan Skillfish SMU GPU clocks while surfacing real `bc250_vrm`, `k10temp`, `nct6686`, and `cpufreq` telemetry.

---

## 5. Demon's Souls (`PPSA01341`) Controlled A/B Diagnosis & Promotion

Controlled A/B on `PPSA01341 01.007.000` with identical isolated saves, Helix FSR 4 Performance (`1080p → 4K`), FSR 3.1 FG, and per-game zswap (`Auto → Y`):

| Backend | Executable | Result | Key Evidence |
| --- | --- | --- | --- |
| **Legacy `0.1.0` compat** (`KYTYPS5_LEGACY_UPSCALER_BACKEND=1`) | `kyty_emulator_launcher_taa_fg` (`ce11e334`) | **FG paused under memory pressure (`0` generated frames presented)** | `[native upscaler] framegen paused=1 why="memory" available_mib=5 gtt_mib=13533 need_mib=324`; `framegen_pairing flips=3000 image=0 same=0 no_image=3000`; `hlx=4.32 ms`, `zswap N→Y→N`, `0` faults |
| **Consolidated `0.1.2` Run 1** (`70 s`) | `kyty_emulator_native` (`6fad2ddf`) | **PASS — locked `30.00 → 60.00 FPS` (`fg_pct=50.0%`)** | `150 gen + 150 real` presents / 5s; `hlx=5.4–5.9 ms`, `fg_gpu=5.77–6.54 ms`, `gtt_peak=13.68 GiB`, `zswap N→Y→N`, `0` faults |
| **Consolidated `0.1.2` Run 2** (`85 s`, steady `46.0–84.3 s`) | `kyty_emulator_native` (`6fad2ddf`) | **PASS — locked `29.96 → 59.94 FPS` (`fg_pct=49.98%`)** | `150 gen + 151 real` presents / 5s; `p50=33.34 / p95=33.61 / p99=33.82 ms`; `hlx=7.03 ms (0 failures)`; `fg_gpu=6.86 ms`; `gtt_peak=13.67 GiB`; `zswap N→Y→N`; `0` faults |

**Decision:** Promoted `PPSA01341` to the consolidated `0.1.2` core by default (giving Demon's Souls active 2× FSR 3.1 FG, live Graphics Settings, Hardware Centre, and extended overlay together); `KYTYPS5_LEGACY_UPSCALER_BACKEND=1` remains available as an explicit fallback.

---

## 6. Matched Steady-State Gameplay Suite (Excluding Loading)

All runs below were captured on consolidated `0.1.2` pre-upscaler-unification build (`6fad2ddf`) with `KYTY_TELEMETRY_LOG` (1 Hz CSV) + `KYTY_FRAMEGEN_TIMING=1` on isolated XDG/HOME + copied saves. Every run completed cleanly with **0 OOMs, 0 VM page faults, 0 ring timeouts (in-game and shutdown), 0 leftover processes, graceful `SIGINT` exit, and unchanged host state**. (The final rebuilt cores `d7eabe5c` / `9c9af7d2` at `ca46c02f1` add selective `.menu.json` persistence, unified output-relative `TargetSize`/`1080p` upscaling, keeping VRR active during standard 2× FSR 3 FG while pausing only for `Fsr3Dynamic`, cached sysfs / zero BC-250 SMU lock contention in `hostStats.cpp`, `KYTY_ACM_CACHE_IDLE_S=180`, MastaG `NativePatchedShaderHash` (`3ed898928`), and Superkeka `#60` AVX2+FMA ACM FFT/MAC; live gameplay re-measurement is pending user interactive confirmation.)

| Title (`Title ID`) | Core & Effective Settings | Steady Window (Excl. Loading) | Rendered → Displayed FPS | Active FG % (Real Presents) | p50 / p95 / p99 (ms) | HLX / FG GPU (ms) | Peak GTT | Zswap | VRR / FG Pacing |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| **Demon's Souls** (`PPSA01341`) | Consolidated `0.1.2`, HLX FSR 4 Perf, FSR 3 FG, `HLX_EARLY=1` | `46.0–84.3 s` (39 s) | **29.96 → 59.94** | **49.98%** (`150 gen + 151 real / 5 s`) | `33.34 / 33.61 / 33.82` | `7.03 / 6.86` | `13.67 GiB` | `N→Y→N` | VRR auto-paused during FG |
| **Marvel's Wolverine** (`PPSA03671`) | Consolidated `0.1.2` OOB, HLX FSR 4 Bal, FSR 3 FG, `AMM_APR_ORDER=0` | `40.9–78.9 s` (39 s) | **29.99 → 59.99** | **50.00%** (`150 gen + 150 real / 5 s`) | `33.35 / 33.87 / 34.02` | `4.64 / 3.53` | `12.90 GiB` | `N→N→N` | VRR auto-paused during FG |
| **Ghost of Yōtei** (`PPSA26344`) | Consolidated `0.1.2`, HLX FSR 4 Perf, FSR 3 FG, `HLX_EARLY=1` | `50.3–88.6 s` (39 s) | **29.98 → 59.94** | **50.02%** (`151 gen + 151 real / 5 s`) | `33.34 / 33.69 / 36.12` | `4.75 / 3.75` | `13.53 GiB` | `N→Y→N` | VRR auto-paused during FG |
| **ASTRO BOT** (`PPSA21567`) | Consolidated `0.1.2` OOB, HLX FSR 4 Quality (`1440p → 4K`), FG Off, `hw_lod=True`, `cpu_lod_scan=False`, `arena_alloc=False` | `35.0–68.4 s` (34 s) | **49.52 → 50.19** | **0.0%** (FG Off) | `20.41 / 21.97 / 23.38` | `4.89 / —` | `13.26 GiB` | `N→N→N` | VRR follows flips |

### Engineering Diagnostic (`PPSA38500` ACM Audio / FG / Zswap Policy)
- **Consolidated `0.1.2`** (`kyty_emulator_gta_vi`, HLX DLSS E Perf, FSR 3 FG, `KYTY_ACM_STATS=1`, `zswap N→N→N`): steady window `35.6–63.9 s` (29 s) recorded **`29.40 → 44.07 FPS`** (`fg_pct=13.71%`, `p50=33.38 / p95=35.22 / p99=44.00 ms`, `hlx=4.32 ms`, `fg_gpu=2.27 ms`, `gtt_peak=11.13 GiB`, `0` faults, VRR auto-paused during FG).
- **ACM Convolution Reverb telemetry:** `[acm] conv in 10.0 s: 18315–19308 jobs (16727–17732 with sound), 50.3–58.3 us each, cache 33.9–35.2 MiB, 0 dropped`.
- **Honest scope note:** Interactive in-game phone calls / TV cutscenes on a physical wired DualSense speaker were not manually played during this automated benchmark; `AudioOut2PortGetState` and `DualSense` left-to-right speaker mirroring were verified via unit tests and code/build audit.

---

## 7. Real-Trace `AutoTune` Validation

Packaged `KytyPS5.dll` `AutoTune.ParseTrace()` + `AutoTune.Analyze()` executed against all 5 real captured `telemetry.csv` traces (after adding the `PPSA21567` fixed-4K template guard):

| Real Trace | Parsed Samples / Median FPS / Peak GTT | Conservative Proposed Changes |
| --- | --- | --- |
| Demon's Souls (`PPSA01341`) | `73` samples, `30.0 → 60.0 FPS`, `13.67 GiB` | `framegen: fsr3 → off` (near 13.85 GiB ceiling), `upscale_output: 3840x2160 → 2560x1440` |
| Marvel's Wolverine (`PPSA03671`) | `74` samples, `29.99 → 59.98 FPS`, `12.90 GiB` | `upscale_output: 3840x2160 → 2560x1440` |
| Ghost of Yōtei (`PPSA26344`) | `85` samples, `29.94 → 59.96 FPS`, `13.53 GiB` | `framegen: fsr3 → off`, `upscale_output: 3840x2160 → 2560x1440` |
| ASTRO BOT (`PPSA21567`) | `63` samples, `53.64 → 53.62 FPS`, `13.26 GiB` | `zswap_shrinker: auto → enabled` (optional); **no** bogus `1440p` output downgrade |
| `PPSA38500` diagnostic | `57` samples, `29.94 → 29.94 FPS`, `11.13 GiB` | `upscale_output: 3840x2160 → 2560x1440` (**respects `zswap=N` safeguard**) |

No overclocking, governor write, or kernel modification was ever recommended.

---

## 8. Excluded Experiments, Limitations & Remaining Publication Blockers

1. **Upstream flip-ahead (`5163fbeb8` + `aee64fcbd`):** Intentionally **excluded** from `0.1.2` rather than merging untested presentation changes. Safe opt-in `KYTY_VBLANK_LEAD_MS` (default `0` ms / Off) already provides DRM CRTC vblank phase lead when explicitly enabled.
2. **Unresolved provenance on inherited compatibility binaries (Publication Blocker):**
   - Exact source-to-object mapping and link inputs remain unresolved for the inherited Beta 16 graphics compatibility binary (`kyty_emulator_auto_upscaler` / `astro` / `launcher_taa_fg` / `upscaling`, `sha256: ce11e3343764...`) and Beta 11 legacy routes (`kyty_emulator_fast` / `fast_guard` / `audio` / `guard`). They are strictly labeled `inherited_unchanged_from_0_1_1` in `BUILD-MANIFEST.json`.
3. **DeckyHub version synchronization (Publication Blocker for Issue #6):**
   - AppImage/TAR distribution alone does not resolve DeckyHub's mismatch (`#6`); publishing `v0.1.2` must also attach the synchronized `KytyPS5-Native-BC-250-0.1.2-Decky.zip` (or update DeckyHub's upstream repository target).
4. **Hardware / test scope limits:**
   - Physical display VRR behavior varies by monitor/HDMI/DP link and was not tested across third-party VRR monitors (do not claim VRR support on unverified displays).
   - Multi-hour endurance sessions have not been formally benchmarked for every title.
   - `nct6686` fan controls remain read-only; `/sys/module/zswap/parameters/shrinker_enabled` requires opt-in `--install-zswap-helper`.
