# KytyPS5 Native BC-250 0.2.1

## Highlights

- **Native inline QSSR upscaler (`KYTY_UPSCALER=qssr`, user-supplied PRX).** Runs Sony's QSSR (`libScePsmlMfsr2b.prx`) directly on BC-250 KFD compute inside the game's command stream with zero staging copies and no Wine/Proton helper (`~164 MiB` at 4K, `~2.9 ms`/frame — `~395 MiB` lighter than HLX DLSS). Switchable live in the PS button menu alongside HLX FSR 4 and DLSS.
- **User-supplied QSSR PRX import.** KytyPS5 does not bundle `libScePsmlMfsr2b.prx`. Add your own `libScePsmlMfsr2b.prx` (or extract it from your Control Resonant `.lz4.zar`/`.zar` archive or folder) via **Settings → Updates → Add QSSR PRX**, `./KytyPS5-Native-BC-250-0.2.1-x86_64.AppImage --setup-qssr <path>`, or `--import-upscalers --qssr <path>`. If not installed, selecting QSSR falls back cleanly to the game's own upscaler with setup instructions.
- **Native KFD FSR 3.1.4 Frame Generation (no Vulkan bridge on Direct Present).** Runs FSR 3.1.4 optical flow and interpolation directly on KFD compute with support for 8-bit `BGRA8`, 10-bit `A2B10G10R10` SDR/HDR PQ, fixed 2x and dynamic-phase generation, accurate KFD memory budgeting (`Fsr3::KfdBytesFor`), stale scan-out frame reaping under VRAM pressure, and automatic async Vulkan FSR 3 handoff if Direct Present falls back to a Vulkan FIFO swapchain.
- **Direct presentation through Gamescope & MastaG `bc250` sync.** Direct display presentation (`KYTY_DIRECT_PRESENT=1` for PPSA38500), `WaitUntilSafeForRendering` hold, HUD plane, zero-copy frame generation, scan-out VRAM budget guard, and upstream fixes through MastaG `#91`–`#96` (`KYTY_NATIVE_GPU_EMIT_STOP` on compute buffers, DualSense multi-pad & 3.5 mm headphone routing, light-bar restore, dynamic cadence stall recovery, AMPR `EBUSY`/`EPERM` handling, lazy ZArchive cache init, and AJM sound memory live switch).
- **Runs on glibc 2.38+.** Main core and launcher stay at glibc 2.38 with zero external `libstdc++` requirement; the v0.1.9 TAA core stays included for non-PSSR TAA / FSR 3 inputs.

## Install or update

- **AppImage:** `chmod +x KytyPS5-Native-BC-250-0.2.1-x86_64.AppImage` and start it. Without FUSE, add `--appimage-extract-and-run`.
- **Portable:** extract `KytyPS5-Native-BC-250-0.2.1-x86_64.tar.gz` and run `./AppRun`.
- **From 0.2.0 / 0.1.x:** the built-in updater (**Settings → Updates**) offers 0.2.1 with SHA-256 verification and automatic rollback backup. Saves, settings, and imported HelixSR files stay intact.
- **Optional QSSR setup (bring your own PRX):** open **Settings → Updates → Add QSSR PRX** or run:
  ```bash
  ./KytyPS5-Native-BC-250-0.2.1-x86_64.AppImage --setup-qssr /path/to/libScePsmlMfsr2b.prx
  # or extract directly from your Control Resonant .lz4.zar / .zar / folder:
  ./KytyPS5-Native-BC-250-0.2.1-x86_64.AppImage --setup-qssr /path/to/ControlResonant.lz4.zar
  ```
- For the per-game zswap shrinker, install the optional helper once: `--install-zswap-helper`.

## Good to know

- **PSSR startup.** Ghost of Yōtei and Marvel's Wolverine now start on the PSSR route. On a memory-constrained BC-250, Yōtei may temporarily use plain scaling and pause frame generation.

- **No proprietary files bundled:** No games, keys, firmware, Sony `libScePsmlMfsr2b.prx`, HelixSR files, DLSS models, or Lossless Scaling files are included. Package checks automatically enforce zero `.prx` files in the release.
- **PPSA38500 (01.002.001)** stays on 0.1.9's core and settings unless Native-motion, MAKO, LSFG, or QSSR is selected.
- See [VALIDATION-0.2.1.md](VALIDATION-0.2.1.md) for what was measured on BC-250 hardware and what was not tested.

## Credits

Superkeka, MastaG, Etisare / erewego, Lonewolf0622 (HelixSR), nmzik and the KytyPS5 contributors, humdrum725, Teo, Cralant, txjc06, Sferralove, huntyh, onlinermm, moi952, Kim Hagen, kalpak, addigaz, ebowwa, Antonio Maglione, Connor Howell, Eugenio Segala (MAKO), and everyone named in the changelog and commit history.

---

# KytyPS5 Native BC-250 0.2.0

## Highlights

- **New GPU core.** Superkeka's direct backend runs a game's GPU command buffers in place. Merged with MastaG's BC-250 line and Etisare's development line, about 1,160 commits since 0.1.9.
- **Runs on more systems.** glibc 2.38 is enough (0.1.9 needed 2.44). The package starts on Ubuntu 24.04 and Fedora 43.
- **HelixSR on the game's own PSSR inputs** in PPSA01547 01.003.001, Ghost of Yōtei 02.002.000 and Marvel's Wolverine 01.001.005. Upscaler, render size, frame generation, cheats and graphics settings change live in the PS menu.
- **New frame generation methods there:** Native-motion, MAKO and LSFG, next to FSR 3.
- **All other games keep HelixSR and FSR 3** on 0.1.9's core, which is included and chosen automatically.
- **Fixed:** a GPU lock-up that 0.1.9 also has, frame pacing in Marvel's Wolverine, shadows with Native-motion.
- **Zswap shrinker on Auto** only for Ghost of Yōtei, Demon's Souls and Marvel's Wolverine.

## Install or update

- **AppImage:** `chmod +x KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage` and start it. Without FUSE, add `--appimage-extract-and-run`.
- **Portable:** extract the `.tar.gz` and run `./AppRun`.
- **From 0.1.x:** the built-in updater offers it. Saves, settings and imported HelixSR files stay.
- On Ubuntu and Fedora install a few libraries first; see `docs/INSTALLATION.md`, "Other distributions".
- For the per-game zswap shrinker, install the optional helper once: `--install-zswap-helper`.

## Good to know

- **PPSA38500 (01.002.001)** stays on 0.1.9's core and settings, because it could not be tested with the new core. Choosing Native-motion, MAKO or LSFG uses the new one.
- **Demon's Souls** with HelixSR at 4K and frame generation together uses almost all GPU memory. Frame generation pauses by itself when memory runs short; a 1440p output leaves more room.
- **Not tested:** games on Ubuntu or Fedora, and games on kernels without the BC-250 patches. Reports are welcome.
- No games, keys, firmware, HelixSR files, DLSS models or Lossless Scaling files are included.

## Credits

Superkeka, MastaG, Etisare / erewego, Lonewolf0622 (HelixSR), nmzik and the KytyPS5 contributors, humdrum725, Teo, Cralant, txjc06, Sferralove, huntyh, onlinermm, moi952, Kim Hagen, kalpak, addigaz, ebowwa, Antonio Maglione, Connor Howell, Eugenio Segala (MAKO), and everyone named in the changelog and the commit history.

---

# KytyPS5 Native BC-250 0.1.2

Version 0.1.2 brings major BC-250 usability, performance, telemetry, and graphics customization upgrades on top of 0.1.1: a major **ASTRO BOT performance fix and 1440p → 4K Quality default**, a **13-setting live Graphics Settings menu for Marvel's Wolverine**, an **opt-in display vblank phase lead**, **Hardware Centre** (launcher + PS-button menu), **extended performance overlay & 1 Hz CSV telemetry**, **BC-250 AutoTune & Graphics Lab**, **integrated Archive Converter**, **Auto-Update & HelixSR/DLSS GUI**, **Automatic Trusted Patch Updater**, **Crash Diagnosis & Safe Recovery**, and **Save Backup/Rollback** — plus upstream Superkeka and MastaG core stability fixes.

## Highlights

- **Unified single-pass upscaling (`Render → Output`) & PS-menu override fix.**
  - Every quality preset (`Native AA`, `Ultra Quality`, `Quality`, `Balanced`, `Performance`, `Ultra Performance`) now computes its internal render resolution directly from the selected **Upscaler output resolution** (`4K`, `1800p`, `1440p`, `1080p`, or `Match display`) across the GUI, launcher scripts, startup render-preset generators, and `nativeUpscaler` (e.g., `4K Performance = 1920×1080 → 3840×2160`, `1440p Performance = 1280×720 → 2560×1440`), with a live `Render → Output` readout on the Upscaling page and Home dashboard.
  - Fixed the in-game PS-button menu sidecar (`.menu.json`) so toggling Frame Generation no longer pins `"upscaler":"game"` and silently forces future launches back to Game TAA; active PS-menu overrides are now surfaced with a one-click clear button in the launcher.
- **ASTRO BOT (`PPSA21567`) performance recovery & 1440p → 4K Quality default.**
  - Removed the stale `KYTY_LOD_STATS_MODE=banks` override in `selector-relocated.sh` that caused per-draw CPU `scan_lod_banks()` starvation after commit `d2fca03cb`, restoring `kyty-lodhw` hardware LOD reports and lifting in-level performance from ~25–29 FPS (`p95 64–71 ms`) to **~49–57 FPS (`p95 17.7–24.0 ms`)** with zero faults.
  - Updated out-of-the-box `PPSA21567` defaults to **HLX FSR 4 Quality (1440p → 4K)** with **Frame Generation Off** and cleared conflicting 1440p output overrides on ASTRO BOT's fixed-4K templates.
  - Shader patch arena (`32 MiB`) now initializes lazily on the first patched shader (`0 MiB` pinned on titles with zero patched shaders such as ASTRO BOT).
- **Demon's Souls (`PPSA01341 01.007.000`) & Marvel's Wolverine (`PPSA03671 01.001.005`) promoted to the consolidated 0.1.2 core.**
  - Controlled BC-250 A/B showed the inherited 0.1.0 compatibility upscaler paused FSR 3.1 FG on Demon's Souls under memory pressure (`0` generated frames presented), whereas consolidated `0.1.2` ran cleanly at locked **29.96 → 59.94 FPS** (`fg_pct=49.98%`, `zswap N→Y→N`, `0` faults) with live Graphics Settings, Hardware Centre, and extended overlay together.
  - Fixed the circular AMM↔APR cross-queue deadlock (`KYTY_AMM_APR_ORDER=0` for `PPSA03671`) that previously stalled Wolverine at 2 FPS on the consolidated core, unlocking HelixSR FSR 4 + FSR 3 FG (**29.99 → 59.99 FPS**, `0` HLX failures), Hardware Centre, extended performance overlay, and a 13-setting live Graphics Settings menu (`60 FPS (60 Hz)` cheat conflict detection at `0x9b7c0c8`) out of the box.
  - Every tested title now defaults to the consolidated `0.1.2` core (`KYTYPS5_LEGACY_UPSCALER_BACKEND=1` preserves optional 0.1.0 fallback).
- **Dedicated PS5 Gaming Mode fixed-refresh default & VRR/FG coexistence.**
  - Dedicated PS5 Gaming Mode (`ps5-minimal-compositor`) now defaults to fixed-refresh Gamescope DRM output (`--adaptive-sync`, `--force-composition`, and `--disable-layers` are opt-in via flags or config) to prevent black-screen re-syncs on keyboard/mouse input (#8).
  - Native FSR 3.1 Frame Generation now automatically pauses host-side VRR pacing while active so VRR never disrupts FG cadence (#3), and explicit `KYTY_VRR=0|1` overrides pass cleanly through `selector-relocated.sh`.
- **AudioOut2 / DualSense speaker fixes, exit-65 crash classification & Decky metadata sync.**
  - Ported `AudioOut2PortGetState` controller-output routing, DualSense mono left-to-right speaker mirror, and ACM FFT block-0 cap (#7); improved `CrashDiagnostics` exit-65 classification for guest faults/unresolved imports (#5); synchronized `decky-plugin` version metadata (`0.1.2`) with reproducible Decky ZIP packaging (#6).
- **Opt-in display vblank phase lead (`KYTY_VBLANK_LEAD_MS`, Superkeka `aee64fc`).**
  - Uses DRM CRTC sequence timing to keep the fixed-rate vblank timer at a chosen lead ahead of the host display's vblanks.
  - Strictly opt-in (`0` ms / Off by default, zero overhead when off) and configurable under **Developer → Presentation and frame pacing** (`Off / 1 / 2 / 4 / 6 / 8 ms`).
- **Hardware Centre & `cyan-skillfish-governor` D-Bus integration.**
  - Available in both the launcher GUI and the in-game PS-button menu.
  - Displays truthful BC-250 VRM, CPU `k10temp`, `nct6686` fan, policy-vs-actual clock, RAM/Swap/zswap, and DRM VRAM/GTT metrics while marking known Cyan Skillfish SMU register glitches (`0°C` / `42V` / `356W`) as `Unavailable`.
  - Read-only by default; unlocking bounded `com.cyanskillfish.Governor` D-Bus controls enforces `Allowed` range clamping with pre-edit snapshots and one-click restore.
- **Extended `performanceOverlay`, BC-250 AutoTune & Graphics Lab.**
  - Overlay shows **Rendered vs Displayed FPS**, exact **p50 / p95 / p99 / worst** frametimes, VA map waits, archive I/O waits, measured **Helix GPU ms**, opt-in **FrameGen GPU ms** (`KYTY_FRAMEGEN_TIMING=1`), and opt-in local **1 Hz CSV telemetry** (`KYTY_TELEMETRY_LOG`).
  - **AutoTune** analyzes real captured traces (never guesses without telemetry) to propose conservative, reversible 16 GiB BC-250 recommendations respecting per-title policies.
  - **Graphics Lab** archives local runs for side-by-side screenshot and frametime A/B comparison.
- **Integrated Archive Converter, Auto-Update, Patch Updater, Safe Recovery & Save Tools.**
  - **Archive Converter:** Folder ↔ ZAR (Zstd) ↔ KYL4 (LZ4/LZ4-HC) including direct ZAR ↔ KYL4 transcode, SHA-256 + block-decode verification, and profile/Steam shortcut migration preserving `appid`.
  - **Auto-Update & HelixSR/DLSS GUI:** SHA-256 + ELF verified AppImage updates with rollback and guided HelixSR import / opt-in local DLSS Model E setup.
  - **Patch Updater & Safe Recovery:** Allowlisted trusted JSON patch updates preserving user toggles, evidence-based crash diagnosis, one-click per-game Safe Launch, and redacted local crash report export.
  - **Save Backup/Rollback & Local Profile Share:** SHA-256 verified save zip snapshots (with automatic pre-restore safety backup) and sanitized `.kyty-profile.json` export/import.
- **Upstream core stability & Linux 7.3 fixes (Superkeka & MastaG).**
  - Linux 7.3 `bc250-amdgpu` patch support, PlayGo missing chunk list fix, audio thread CPU isolation, external userptr `mlock2(..., MLOCK_ONFAULT)`, opt-in SAROS KFD map flush & atomic align (`PPSA07631.json`, OFF by default), ACM reverb cache pruning + `AcmPages` mmap, ZArchive fast-KYL4 overflow guard, and read-only `bc250-fixes 1-6` checks in `doctor.py`.

## Containers & Installation

- **AppImage:** `KytyPS5-Native-BC-250-0.1.2-x86_64.AppImage` (`chmod +x` and run, or use `--appimage-extract-and-run` without FUSE).
- **Portable archive:** `KytyPS5-Native-BC-250-0.1.2-x86_64.tar.gz` (extract and run `./AppRun`).
- **Checksums & records:** `SHA256SUMS`, `BUILD-MANIFEST.json`, `ELF-ABI.json`, `FILES.sha256`, `VALIDATION-0.1.2.md`, `CHANGELOG.md`, `RELEASE-NOTES.md`, `KytyPS5-Native-BC-250-0.1.2-Decky.zip`.

No games, private saves, console firmware, keys, DLSS models, HelixSR non-redistributable ZIP files, or commercial Lossless Scaling DLLs are bundled.

## Known limitations

- `/sys/module/zswap/parameters/shrinker_enabled` is a global Linux kernel parameter; per-game switching requires opting in to `--install-zswap-helper`.
- `nct6686` fan controls remain read-only (no blanket `sudo`), and live GPU clock readings from `amdgpu` SMU registers are truthfully marked `Unavailable` when `fix-freq = false` in `cyan-skillfish-governor-smu`.
- Inherited 0.1.0 / Beta 11 fallback compatibility binaries remain carried unchanged for rollback routes only; see `BUILD-MANIFEST.json` and `VALIDATION-0.1.2.md` for exact provenance and ABI floor details.
- Multi-hour endurance sessions have not been formally benchmarked for every title.
