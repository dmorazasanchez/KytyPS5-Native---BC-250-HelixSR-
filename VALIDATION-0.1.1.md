# KytyPS5 Native BC-250 0.1.1 Validation Report

Date: 2026-12-06.

Host: CachyOS BC-250, kernel `7.3.7-2.481-cachyos-bc250` (`bc250-fixes 1-5`, `amdgpu.bc250_prt_remainder_huge=Y`, `bc250_gfx_eop_events=2`, `bc250_vm_flush=2`), 16 GB unified RAM (14 GiB GTT), 16 GB swapfile, `zswap.enabled=Y`, `zswap.shrinker_enabled=N`, Mesa RADV (GFX1013).

## Build & ABI Verification

- **Consolidated backends:**
  - `kyty_emulator_native` and `kyty_emulator_gta_vi` (fast parallel archive reader): SHA-256 `31a3ecee20eaa6c42f3209e9d7242568294b708324a5efb617837984b54356a2`, max `GLIBC_2.38`.
  - `kyty_emulator_archive_compat` (serial archive reader): SHA-256 `1fef470ff4758e0c51d5e9688c01ab10cb8f740c784322e694b90bef7b787d08`, max `GLIBC_2.38`.
  - Built cleanly from the release source tree via `beta/packaging/build-release-0.1.1.py`.
- **Helix IPC helper (`beta/hlx-helper`, MIT):**
  - `upscalers/helper/hlx_server.exe.so`: SHA-256 `00f8b2c563e5...` (early release & early start hand-off).
- **Per-game zswap shrinker binaries (`tools/bc250-zswap`, GPL-2.0-only):**
  - `bin/kyty-zswap-lease` and `system/kyty-zswap-helper` compiled from source; exact digests recorded in `BUILD-MANIFEST.json`; zero absolute `RPATH`/`RUNPATH`.
- **No unauthorized assets or developer paths:**
  - Zero developer home paths in project text/config/script files (`check-package.py`).
  - Zero bundled games, saves, firmware, keys, DLSS models, HelixSR 3.4.1 ZIP binaries, or commercial `Lossless.dll`.
  - All bundled cheat files verified against exact executable SHA-256 and shipped with every entry initially `enabled: false`.

## Automated Test Suites

- **Launcher self-test (`AppRun --verify`):** **201 / 201 checks passed; 129 native settings retained**, including per-game graphics settings, archive discovery (`.zar`, `.lz4.zar`, `.lz4`), controller/audio verification, per-game zswap shrinker policies & UI status badges, and all 7 new Developer controls (`KYTY_THREAD_LAYOUT`, `KYTY_THREAD_RT`, `KYTY_AMM_VA_BATCH`, `KYTY_AMM_U1`, `KYTY_AMM_DEMOTE`, `KYTY_AMM_RESIDENT_PACK`, `KYTY_NATIVE_GPU_KEPT_REMAP`).
- **Audio ACM tests (`AcmConvReverbTests`):** **7 / 7 PASS** in both async and sync modes (worst error `4.25e-07` / `4.7e-06`), including regression coverage for the `g_acm_fft_slots` address-reuse fix (`20d90f20d`).
- **Zswap helper & lease suite (`tools/bc250-zswap/test-zswap-helper.py`):** **48 / 48 PASS**, covering argument validation, unavailable zswap, permission denial, unsupported kernels, concurrent non-conflicting and conflicting leases, normal exit, crash/SIGKILL cleanup, failed launch restoration, external policy preservation, and systemd helper restart recovery.
- **KYL4 archive scanner parity:** Verified `liblz4` and pure-Python `_lz4_block` fallback in `tools/upscaler-scan/kyty_upscaler_scan/gamefs.py` produce byte-identical output on KYL4 archives.
- **Clean-XDG portability:** Both the final AppImage and extracted `.tar.gz` are verified in isolated temporary `HOME`/`XDG_*` directories with no pre-existing Kyty installation (`--verify`, `--doctor --json`, `--install-zswap-helper --dry-run`, `--help`).

## Matched Uncapped A/B Matrix (GTA VI, `7.3.7-2.481`)

90-second traversal route, uncapped (`Unlock FPS` + `--present-mode Mailbox`), Helix DLSS Model E Performance + FSR 3 FG, `Auto` zswap shrinker (`N -> N -> N`), `KYTY_AMM_STATS=1`, `KYTY_ACM_STATS=1`:

| Configuration | Isolated Variables | FPS (`worst 10s`) | `p50 / p95 / p99` (ms) | `>40 ms` | Page-table wait (ms/s) | `amm p90 / apr p90` (ms) | Hand-off (ms) | `kept_huge` delta | `flush_to / faults / OOM` |
|---|---|---|---|---|---|---|---|---|---|
| `base` | `VA_BATCH=0, U1=0, RT=1, ksoft=TS` | 33.19 (`32.0`) | `30.5 / 32.9 / 34.1` | `0.00%` | 28.48 | `3.25 / 6.50` | 1.54 | +6,039 | `0 / 0 / 0` |
| `vabatch` | `VA_BATCH=1, U1=0, RT=1, ksoft=TS` | 32.75 (`31.0`) | `30.6 / 33.4 / 34.5` | `0.08%` | 20.09 (`-29.5%`) | `6.50 / 10.32` *(524 ms p99 spike)* | 1.69 | +6,425 | `0 / 0 / 0` |
| `u1` | `U1=1, RT=1, ksoft=TS` | 33.15 (`32.0`) | `30.3 / 33.1 / 34.2` | `0.00%` | 19.53 (`-31.4%`) | `5.16 / 6.50` | 1.53 | +5,802 | `0 / 0 / 0` |
| **`sk-nort` (0.1.1 default)** | **`VA_BATCH=1, LAYOUT=1, RT=0, ksoft=TS`** | **33.40 (`32.7`)** | **`29.9 / 33.0 / 34.3`** | **`0.00%`** | **14.67 (`-48.5%`)** | **`5.16 / 4.09`** *(p99 `<13 ms`)* | **1.42** | +6,090 | `0 / 0 / 0` |
| `rt-fifo99` | `VA_BATCH=1, LAYOUT=1, RT=1, ksoft=FF:99` | 33.03 (`32.4`) | `30.2 / 33.4 / 34.6` | `0.04%` | 20.05 (`-29.6%`) | `6.50 / 10.32` *(p99 `<52 ms`)* | 2.16 | +6,284 | `0 / 0 / 0` |

Manual 1440p native-TAA comparison also confirmed the integrated 0.1.1 build outperforms stock upstream builds on this board.

## Multi-Game Regressions (`7.3.7-2.481`, Per-Game Shrinker + Helix/FG)

| Game | Backend | Settings & Zswap Policy | Result |
|---|---|---|---|
| **GTA VI** (`PPSA38500`) | Consolidated | Helix DLSS E Performance + FSR 3 FG, `Auto -> Disabled` (`N -> N -> N`), `LAYOUT=1 RT=0` | **PASS** — `33.40 fps` uncapped (`worst 10s 32.7`), `14.67 ms/s` page-table wait, `1.42 ms` hand-off, `bc250_prt_remainder_huge` active, 0 faults / 0 OOM. |
| **Ghost of Yōtei** (`PPSA26344`) | Consolidated | Helix FSR 4 Performance + FSR 3 FG, `Auto -> Enabled` (`N -> Y -> N`), `LAYOUT=1 RT=0` | **PASS** — 60s gameplay (`105s` total), `29.85 fps` (`p99 37.0 ms`), 7 Helix windows, 0 failures, `0.21 ms` hand-off, FSR 3 FG `active=1`, `bc250_prt_remainder_huge` active, exact shrinker restore `Y -> N`, 0 faults / 0 OOM. |
| **Demon's Souls** (`PPSA01341`) | 0.1.0 compat (`ce11e3343764`) | Helix FSR 4 Performance + FSR 3 FG, `Auto -> Enabled` (`N -> Y -> N`) | **PASS** — 60s gameplay, 8 Helix windows, 0 failures, FSR 3 FG `active=1`, GTT peak `13.58 GiB`, exact shrinker restore `Y -> N`, 0 faults / 0 OOM. |
| **ASTRO BOT** (`PPSA21567`) | Consolidated | Helix FSR 4 + FSR 3 FG, `Auto -> Unchanged` (`N -> N -> N`) | **PASS** — 60s gameplay, `48.34 fps` (`p50 20.7 ms`, `p99 24.1 ms`, `worst 10s 47.8`), 10 Helix windows, 0 failures, `0.51 ms` hand-off, FSR 3 FG `active=1`, `bc250_prt_remainder_huge` active, 0 faults / 0 OOM. |
| **Marvel's Wolverine** (`PPSA03671`) | 0.1.0 compat | Helix FSR 4 Quality + FSR 3 FG (verified in 0.1.1 baseline) | **PASS** — 172s gameplay, Helix 0 failures after start, FSR 3 FG active, unchanged compat route. |

## Known Limitations

- **Global zswap shrinker parameter:** `/sys/module/zswap/parameters/shrinker_enabled` affects the whole host during active leases. Automatic per-game toggling requires the opt-in `kyty-zswap-helper` service (`--install-zswap-helper`). Without it, or on kernels without zswap shrinker support, Kyty launches normally without altering host state.
- **16 GB memory ceiling on Ultra Quality + FG:** Ultra Quality presets combined with FSR 3 frame generation in Ghost of Yōtei and Demon's Souls can exceed 16 GB unified memory; Performance presets with per-game zswap shrinker enabled are verified.
- **Long-session endurance:** Multi-hour play sessions have not been formally timed across all titles.
- **Pre-existing Demon's Souls startup stall:** A rare startup GPU watchdog stall (exit 70) predates 0.1.1 and can occur occasionally on boot.
- **`bc250-ksoftirqd-rt.service`:** Not required with 0.1.1's `KYTY_THREAD_RT=0` default; users who install `bc250-fixes 1-5` only need it if explicitly enabling `KYTY_THREAD_RT=1`.
