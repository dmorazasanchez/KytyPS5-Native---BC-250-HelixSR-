# KytyPS5 Native — AMD BC-250

[![Support development on Ko-fi](https://img.shields.io/badge/Ko--fi-Support%20development-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/davidmorazasanchez)

A free, open-source community fork of **[Superkeka's KytyPS5-Native](https://github.com/superkeka/KytyPS5-Native)**, integrating [MastaG's BC-250 work](https://github.com/MastaG/KytyPS5-Native), [Etisare's development line](https://git.positron.app/Etisare/KytyPS5-Native), [Lonewolf's HelixSR](https://github.com/lonewolf0622/HelixSR), and our own launcher, graphics, performance and compatibility improvements.

Built for AMD BC-250 on Linux. No games, firmware, keys, or proprietary neural models are included.

[**Download v0.2.1**](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/tag/v0.2.1) · [Latest release](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/latest) · [All releases](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases) · [Report an issue](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/issues)

## What is new in v0.2.1

- **Native inline QSSR upscaler (`KYTY_UPSCALER=qssr`, user-supplied PRX).** Runs Sony's QSSR (`libScePsmlMfsr2b.prx`) natively on BC-250 KFD compute with zero staging copies and no Wine/Proton helper (`~164 MiB` at 4K, `~2.9 ms`/frame — `~395 MiB` lighter than HLX DLSS). Live-switchable in the PS menu.
- **Clean-room QSSR PRX import (never bundled).** Add your own `libScePsmlMfsr2b.prx` (or extract directly from your Control Resonant `.lz4.zar`/`.zar`/folder) in **Settings → Updates → Add QSSR PRX** or with `--setup-qssr <path>`.
- **Native KFD FSR 3.1.4 Frame Generation.** Runs FSR 3.1.4 directly on KFD compute on Direct Present (no Vulkan bridge), supporting 8-bit `BGRA8`, 10-bit `A2B10G10R10` SDR/HDR PQ, fixed 2x and dynamic-phase generation, accurate KFD memory budgeting, stale scan-out frame reaping, and automatic async Vulkan FSR 3 handoff on FIFO swapchain fallback.
- **Direct presentation through Gamescope & MastaG `bc250` sync.** Direct presentation (`KYTY_DIRECT_PRESENT=1` for GTA VI), HUD plane, zero-copy frame generation, `KYTY_NATIVE_GPU_EMIT_STOP` on compute buffers (`#96`), AMPR `EBUSY`/`EPERM` fixes, DualSense multi-pad & headphone fixes (`#92`/`#94`), and dynamic FG stall recovery (`#95`).

What was tested, and what was not, is in the [validation report](VALIDATION-0.2.1.md). Details are in the [changelog](CHANGELOG.md). No universal FPS improvement is claimed.

<details>
<summary><strong>Earlier versions</strong></summary>

## What is new in v0.2.0

- **New GPU core.** Superkeka's direct backend runs a game's GPU command buffers in place instead of translating them first. It is merged with MastaG's BC-250 line and Etisare's development line: about 1,160 commits since v0.1.9.
- **Runs on more systems.** The launcher and all default routes need glibc 2.38 instead of 2.44. The complete package starts on Ubuntu 24.04 and Fedora 43 (package checks; games were tested on CachyOS). Kernels without the BC-250 patches get a safety net for unmapped memory pages automatically.
- **HelixSR on the game's own PSSR inputs in three more games:** PPSA01547 01.003.001, Ghost of Yōtei 02.002.000 and Marvel's Wolverine 01.001.005. The PS menu switches HLX FSR 4 / DLSS Model E, render size, frame generation, cheats and graphics settings while the game runs.
- **More frame generation methods in those games:** Native-motion (uses the game's own motion vectors, the cheapest one in our benchmark), MAKO and LSFG, next to FSR 3. All other games keep FSR 3.
- **Everything else keeps HelixSR and FSR 3 frame generation** on v0.1.9's core, which is included as a second core and chosen automatically at the start.
- **Fixes:** a GPU lock-up that v0.1.9 also has, frame pacing in Marvel's Wolverine, shadows with Native-motion.
- **Memory:** Auto turns the zswap shrinker on only for the games that need it: Ghost of Yōtei, Demon's Souls and Marvel's Wolverine.
- **Privacy:** games are isolated from the network by default (`KYTY_NET_OFFLINE_ISOLATE=0` turns that off).

See the [v0.2.0 validation report](VALIDATION-0.2.0.md).

## What is new in v0.1.9

- **PPSA38500 native PSSR + HelixSR:** uses original linear HDR colour, motion vectors, depth, exposure and 32-phase jitter. Checkerboard silhouette repair improves reconstruction; fused PSSR/FG guides and merged EOP synchronization reduce redundant work. DLSS Model E and FSR 4 are available; the TAA route remains selectable.
- **PPSA38500 native FSR 3.1 frame generation:** fixed 2x interpolation at 1440p or 2160p for 4K output, coalesced Vulkan barriers, RDNA2 v_msad_u8 optical flow, fused depth clear/scatter, fewer blits and multi-buffer direct detiling. Mailbox/VRR pacing prioritizes real-frame presentation.
- **PPSA38500 live graphics controls:** switch DLSS/FSR 4, internal 1080p/1296p/1440p rendering and frame generation from the PS menu. Yotei retains its existing FSR3/AGC route; the PPSA38500-specific PSSR work is not yet ported.
- **Upstream integration:** Superkeka, MastaG (e5246173) and Etisare (84e86e32): GPU memory mapping, WinMap batching, stream rehead/slot reuse, live VM flushing, APR read-ahead, AMPR cross-engine wakeups, CreatedHandles deadlock fix, lock-free ListedHandlesGen, save-data safety, audio/video and KFD cleanup.
- **BC-250 defaults:** updated memory and synchronization settings, with kernel-dependent WinMap and LiveVmFlush failing closed on unsupported kernels. PR #20 adds optional PRT unsynchronized mapping and diagnostics.
- **Launcher and Decky:** fixed accidental relaunch on exit, desktop-mode button visibility and scrolling dialogs; updated Decky plugin and installation instructions.

See the [v0.1.9 release notes and validation report](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/tag/v0.1.9). No universal FPS improvement is claimed; broader gameplay validation remains outstanding.

## Integrated offline trainer update

The supported story-mode profile now has a bundled native trainer in the PS menu. Enable it from Cheats → Integrated trainer (offline). It derives verification data in memory from the user's own exact executable; no game code or guard table is distributed. Kerosene (MIT) and ScriptHook VI NativeDB (CC BY 4.0) are credited in `trainer/`. Some actions depend on separately supplied compatible patches; unsupported actions fail closed. No online use.

## Cumulative v0.1.8 improvements

- Experimental AMM and direct-memory WinMap support, disabled by default; requires a compatible BC-250 kernel.
- Correct 4K Helix reconstruction sizing, adaptive DLSS backend selection, and improved Helix failure diagnostics.
- Optimised native FSR 3.1 interpolation and CPU command recording: headless paired tests measured 6–9% less GPU work and ~1.2 ms less CPU recording per generated frame. One short gameplay comparison measured 2.50 → 2.01 ms median FG cost; overall real FPS did not increase. Experimental low-latency controls remain disabled by default.
- Optional FSR4 tier retry and OOM score adjustment, improved live graphics controls, selected memory, controller and upstream fixes.
- Credit: [Etisare / erewego](https://git.positron.app/Etisare/KytyPS5-Native), MastaG, Superkeka, and all original contributors.

The AppImage and portable TAR have passed package and launcher checks. Actual isolated startup confirmed 6,827/6,827 locally discovered trainer bindings and successful installation; individual gameplay actions and broader multi-title validation remain outstanding. WinMap is optional because initial gameplay comparisons did not establish a universal FPS gain.

## What's new in v0.1.5

- MastaG's live AMM resident packing and memory demotion controls, adapted to the local configuration directory and Safe Launch.
- Render preset reference fix for Helix, preserving generated output-specific render sizes.
- PlayGo chunk validation compatibility and virtual-memory query diagnostics.
- The earlier optional trainer integration was available from Cheats; v0.1.8 supersedes it with the bundled native trainer.
- Fast and serial consolidated cores rebuilt; retained compatibility routes unchanged.

## What's new in v0.1.3

- **Native performance:** consolidated fast and serial cores, selected Superkeka and MastaG memory-mapping, GPU queue, streaming, synchronization and audio improvements; opt-in runtime controls and kernel capability detection.
- **Graphics:** per-game graphics settings, unified render and output resolution presets, optional HelixSR FSR 4 and DLSS Model E reconstruction, 32-phase temporal jitter, native FSR 3.1 frame generation and VRR-aware pacing.
- **Simplified PS-button menu:** resume, monitoring overlay, graphics settings, upscaling, cheats/patches, controllers and exit. Hardware Centre remains in the launcher; redundant in-game sensor controls are removed.
- **Trainer integration included for a popular game:** optional, offline-only BasicMenu by **XeMo / OnlyMoisties**, with verified official download directly from the Cheats menu. Open with R3 + Right. Exact supported game/version checks, native overlay bridge and a vehicle-repair compatibility fix. Experimental; back up your saves. This describes the historical v0.1.3 implementation; v0.1.8 includes its expanded native replacement.
- **Community patches:** expanded, version-checked patch support with original author attribution, shared-hook deduplication, conflict checks, and clear resolution ownership between game-native rendering and Helix. Restart to apply reconstruction changes and multi-byte patch hooks.
- **Archive playback and conversion:** folders, ZAR, fast ZAR and KYL4/LZ4; fast and serial readers, verified archive conversion and per-game profiles.
- **Recovery and diagnostics:** save backups, Safe Launch, crash diagnostics, Graphics Lab A/B comparisons, AutoTune, rendered/displayed FPS and frametime monitoring, optional per-game memory management and launcher Hardware Centre.
- **Built-in updates:** verified AppImage downloads, atomic installation and rollback. Saves, profiles, custom patches and optional trainer files remain in user data. The older public v0.1.1 requires a manual installation of an updater-enabled version first.

</details>

## Getting started

1. Download the AppImage and SHA256SUMS from the [latest release](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/latest).
2. Verify the checksum, make the AppImage executable and launch it.
3. Add a folder or archive containing your legally obtained game files.
4. Start with the Dmorazasanchez performance profile, game-native graphics and frame generation off. Set up optional HelixSR separately if desired.

AppImage and portable TAR packages are available. If FUSE is unavailable, use `--appimage-extract-and-run` or extract the TAR and run `AppRun`.

## Requirements

- AMD BC-250 with a kernel that supports it (AMDGPU/KFD), Mesa RADV, and X11 or Xwayland.
- glibc 2.38 or newer: for example CachyOS, Arch, Fedora 40+, Ubuntu 24.04+. The C++ runtime is included.
- Outside Arch-based systems a few libraries may be missing; see [Other distributions](docs/INSTALLATION.md#other-distributions).

CachyOS is where the games are tested. Use the built-in system doctor (`--doctor`) before changing kernel or memory settings.

## Tested games

Observations on one BC-250, not guaranteed frame rates. "Played" means longer sessions on the 0.2.0 development line, "started" a run of about a minute from the release candidate.

| Game | Version | Tested for v0.2.0 |
| --- | --- | --- |
| PPSA01547 | 01.003.001 | Played with HelixSR DLSS on PSSR, Native-motion and FSR 3 frame generation, cheats and live settings. |
| Ghost of Yōtei | 02.002.000 | Played with HelixSR DLSS and FSR 4 on PSSR, frame generation, live render size, cheats and graphics settings. |
| Marvel's Wolverine | 01.001.005 | Played with HelixSR on PSSR, frame generation, live render size. |
| ASTRO BOT | 01.018.000 | Started: about 60 FPS, plain and with HelixSR FSR 4 Quality (1440p to 4K). |
| Demon's Souls | 01.007.000 | Started: 60 FPS plain; 30 rendered / 60 displayed with HelixSR FSR 4 and FSR 3 frame generation. |
| PPSA38500 | 01.002.001 | Not tested with v0.2.0. It stays on v0.1.9's core and settings, with the lock-up fix. |

See the [compatibility guide](docs/COMPATIBILITY.md) for older observations.

## Decky plugin installation

To use the optional Steam Gaming Mode plugin in `decky-plugin/`:

1. Install Decky Loader and enable **Developer Mode** in Decky settings.
2. Build or unpack `decky-plugin/` (see [`decky-plugin/README.md`](decky-plugin/README.md)):
   ```bash
   cd decky-plugin && pnpm install && pnpm run build
   sudo mkdir -p ~/homebrew/plugins/KytyPS5-Native
   sudo cp -r dist main.py package.json plugin.json ~/homebrew/plugins/KytyPS5-Native/
   sudo systemctl restart plugin_loader
   ```
   Or install a prebuilt plugin ZIP via **Quick Access (`...`) -> Decky -> Developer -> Install Plugin from ZIP**.

## Documentation

[Installation](docs/INSTALLATION.md) · [Graphics & HelixSR](docs/GRAPHICS.md) · [Performance](docs/PERFORMANCE.md) · [Compatibility](docs/COMPATIBILITY.md) · [Troubleshooting](docs/TROUBLESHOOTING.md) · [Build](docs/BUILD.md)

## Credits and licenses

This is a community integration, not the original emulator or reconstruction technology. Credit belongs to the original authors.

- [Original Kyty / InoriRus](https://github.com/InoriRus/Kyty) and [KytyPS5 contributors](https://github.com/KytyPS5/KytyPS5), including nmzik.
- [Superkeka](https://github.com/superkeka/KytyPS5-Native) — native emulator, direct GPU backend, compatibility and foundational GPU work.
- [Etisare / erewego](https://git.positron.app/Etisare/KytyPS5-Native) — development line: GPU, presentation, PSSR and compatibility work.
- [MastaG](https://github.com/MastaG/KytyPS5-Native) and [BC-250 kernel contributors](https://github.com/MastaG/linux-cachyos-bc250) — driver, memory, streaming, audio and synchronization improvements.
- [Lonewolf0622](https://github.com/lonewolf0622/HelixSR) — original HelixSR project. Neon — graphics and performance integration; David / dmorazasanchez — integration, testing, launcher and packaging.
- [XeMo / OnlyMoisties](https://github.com/OnlyMoisties/basic-menu-src) — original BasicMenu trainer. The integration is free, open source and retains original offline/version checks. Font credit: Daniel Hepper, based on Marcel Sondaar.
- Contributors merged for v0.2.0 include humdrum725, Teo, Cralant (LSFG, ambisonics), txjc06 (network isolation), Sferralove (.pkg reader), huntyh, onlinermm, moi952, Kim Hagen, kalpak, addigaz, ebowwa (PR 20), Antonio Maglione and Connor Howell (controllers). The [changelog](CHANGELOG.md) names more.
- Community patch authors, including GeeOhGee, TeeKay87, ZiZc3, Criminal, HSgod, idarius, TaPiOn-, k4k0gh0st, deFIATer/czupryneq, OverkillLabs3, Eizovoid, zer0day, Celogamez, Wander, Yharnam, ToKaMaK0 and other contributors. Upstream patch sources include [HEN-Cheats-Collection](https://github.com/TeeKay87/HEN-Cheats-Collection), [VI-Patch](https://github.com/ZiZc3/VI-Patch) and [KytyPS5 Modules](https://kytyps5.github.io/KytyPS5-Modules/). Individual catalog entries preserve their upstream credits.
- [AMD FidelityFX](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK), [Exzap ZArchive](https://github.com/Exzap/ZArchive), [Zstandard](https://github.com/facebook/zstd), [LZ4](https://github.com/lz4/lz4), [Eugenio Segala / MAKO](https://github.com/eugeniosegala/MAKO), SharpEmu frontend, and Valve, AMDGPU/DRM and Linux contributors.

Native emulator: GPL-2.0-only with original Kyty MIT notices; launcher adaptation GPL-2.0-or-later. See [LICENSE](LICENSE), [original MIT notice](LICENSES/Kyty-MIT.txt), and [third-party notices](beta/packaging/THIRD-PARTY.md). AI tools assisted implementation and review; upstream human authors retain their credit.

Donations are entirely voluntary and do not unlock builds, trainer features or priority support. Please also support the original developers.
