# Validation report: KytyPS5 Native BC-250 0.2.1

What was checked, on what, and what was not. Test machine: one BC-250 (16 GB, 40 active compute units, 14 GiB GTT, swap and zswap on), CachyOS, kernel `7.4.0-cachyos-bc250`, Mesa RADV.

## Games & hardware benchmarks

| Workload / Game | Result |
| --- | --- |
| KFD FSR 3.1.4 hardware bench (`8-bit BGRA8` & `10-bit A2B10G10R10` HDR PQ) | Passed on BC-250 KFD hardware. 10-bit PQ output verified bit-exact against reference; dynamic-phase (`Give`/`GenerateAt`) and fixed 2x both verified. |
| PPSA01547 `01.003.001` — 4K QSSR (user-supplied PRX) + Native KFD FSR 3.1.4 FG | Played live on BC-250: locked 60.00 FPS displayed, ~316 MiB upscaler+FG VRAM footprint (~395 MiB lighter than HLX DLSS), 100% Direct Present; also verified clean stale scan-out reaping and async Vulkan FSR 3 handoff when Direct Present falls back to FIFO swapchain under host streaming load. |
| ASTRO BOT `01.018.000` — 10-bit Native KFD FSR 3.1.4 FG | Played live on BC-250: 50.5 MiB KFD FG footprint (accurate `Fsr3::KfdBytesFor` budget), 1.45–3.28 ms FG GPU time, 56.10 FPS displayed, 0 faults. |
| Ghost of Yōtei `02.002.000` — TAA route 4K zero-copy QSSR (user-supplied PRX) | Played 60s live on BC-250: 163.12 MiB QSSR footprint (net +44 MiB freed compared to the game's own FSR 3.1), 0 faults. |
| Ghost of Yōtei `02.002.000` — PSSR | Ran for 85 seconds on the BC-250 after the zero-block fix. PSSR dispatched and frames continued. Memory pressure triggered plain scaling and paused frame generation in this run. |
| Marvel’s Wolverine `01.001.005` — PSSR | Ran for 85 seconds on the BC-250 after the 1440p startup fix. 4K QSSR started and 10-bit KFD FSR 3.1.4 generated frames. |

## Not tested

- **PPSA38500 `01.002.001`:** stays on `v0.1.9`'s TAA core and settings unless Native-motion, MAKO, LSFG, or QSSR is selected.
- Games on Ubuntu, Fedora, SteamOS, or Bazzite, and games on kernels without the BC-250 patches.
- Multi-hour endurance sessions on every title.

## Automated checks

The full native test run passed all 140 CTest cases outside the two picture suites. The two suites ran separately and passed 741 picture tests and 49 playback tests.

- **Core C++ test suites:** `native_gpu_pssr_bridge_tests` (507 checks), `image_pipeline_tests`, `picture_tests` (49/49 run tests + all picture tests), `fg_kfd_record_tests`, `frame_display_tests`, `presenter_framegen_tests`, and `video_out_direct_tests` all passed.
- **Start script & packaging tools:** `65/65` tests passed across all `beta/packaging/test_*.py` suites (selector, `main-core-env`, updater + QSSR import/status/remove, `doctor`, pacing, WinMap, MastaG defaults, HelixSR skip guard, protected fixes).
- **Launcher self-tests (`--verify`):** `300/300` checks passed inside the mounted AppImage; `145` native settings retained.
- **Package, ABI, hash & licensing audit:** `252/252` strict checks in `check-package.py` passed — including automated zero-PRX enforcement (no `*.prx` or `*mfsr2b*` in package), bundled `extract-qssr.py` verification, isolated `--setup-qssr` accept/reject test, `doctor.py` `optional.qssr` check, `updater.py` `qssr` status check, missing-PRX fallback to game upscaler, `check-native-abi.py` (`kyty_emulator_native`/`gta_vi` max `GLIBC_2.38`, zero `GLIBCXX`), `FILES.sha256`, and developer path-leak scan.
- **Decky plugin (`kytyps5-native-decky-0.2.1.zip`):** built cleanly with `pnpm --frozen-lockfile` + Rollup and verified against `v0.2.1` metadata.
