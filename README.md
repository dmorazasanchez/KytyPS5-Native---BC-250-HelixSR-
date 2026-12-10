# KytyPS5 Native — AMD BC-250

[![Support development on Ko-fi](https://img.shields.io/badge/Ko--fi-Support%20development-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/davidmorazasanchez)

A free, open-source community fork of **[Superkeka's KytyPS5-Native](https://github.com/superkeka/KytyPS5-Native)**, integrating [MastaG's BC-250 work](https://github.com/MastaG/KytyPS5-Native), [Lonewolf's HelixSR](https://github.com/lonewolf0622/HelixSR), and our own launcher, graphics, performance and compatibility improvements.

Built for AMD BC-250 on Linux. No games, firmware, keys, or proprietary neural models are included.

[**Download the latest public release**](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/latest) · [All releases](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases) · [Report an issue](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/issues)

**Latest public release:** [v0.1.5](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/tag/v0.1.5) — Upstream integration — available through the built-in updater on updater-enabled installations.

## What's new in v0.1.5

- MastaG's live AMM resident packing and memory demotion controls, adapted to the local configuration directory and Safe Launch.
- Render preset reference fix for Helix, preserving generated output-specific render sizes.
- PlayGo chunk validation compatibility and virtual-memory query diagnostics.
- The optional verified offline trainer integration remains available from Cheats. The original plugin is downloaded separately.
- Fast and serial consolidated cores rebuilt; retained compatibility routes unchanged.

## What's new in v0.1.3

- **Native performance:** consolidated fast and serial cores, selected Superkeka and MastaG memory-mapping, GPU queue, streaming, synchronization and audio improvements; opt-in runtime controls and kernel capability detection.
- **Graphics:** per-game graphics settings, unified render and output resolution presets, optional HelixSR FSR 4 and DLSS Model E reconstruction, 32-phase temporal jitter, native FSR 3.1 frame generation and VRR-aware pacing.
- **Simplified PS-button menu:** resume, monitoring overlay, graphics settings, upscaling, cheats/patches, controllers and exit. Hardware Centre remains in the launcher; redundant in-game sensor controls are removed.
- **Trainer integration included for a popular game:** optional, offline-only BasicMenu by **XeMo / OnlyMoisties**, with verified official download directly from the Cheats menu. Open with R3 + Right. Exact supported game/version checks, native overlay bridge and a vehicle-repair compatibility fix. Experimental; back up your saves. The original trainer plugin is downloaded separately, not bundled.
- **Community patches:** expanded, version-checked patch support with original author attribution, shared-hook deduplication, conflict checks, and clear resolution ownership between game-native rendering and Helix. Restart to apply reconstruction changes and multi-byte patch hooks.
- **Archive playback and conversion:** folders, ZAR, fast ZAR and KYL4/LZ4; fast and serial readers, verified archive conversion and per-game profiles.
- **Recovery and diagnostics:** save backups, Safe Launch, crash diagnostics, Graphics Lab A/B comparisons, AutoTune, rendered/displayed FPS and frametime monitoring, optional per-game memory management and launcher Hardware Centre.
- **Built-in updates:** verified AppImage downloads, atomic installation and rollback. Existing updater-enabled installations can detect v0.1.5. Saves, profiles, custom patches and optional trainer files remain in user data. The older public v0.1.1 requires a manual installation of an updater-enabled version first.

## Getting started

1. Download the AppImage and SHA256SUMS from the [latest public release](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/latest).
2. Verify the checksum, make the AppImage executable and launch it.
3. Add a folder or archive containing your legally obtained game files.
4. Start with the Dmorazasanchez performance profile, game-native graphics and frame generation off. Set up optional HelixSR separately if desired.

AppImage and portable TAR packages are available. If FUSE is unavailable, use `--appimage-extract-and-run` or extract the TAR and run `AppRun`.

## Requirements

AMD BC-250 (x86-64-v3), compatible AMDGPU/KFD kernel, Mesa RADV/Vulkan, and X11 or Xwayland. CachyOS is the tested distribution; other distributions must meet the host driver and library requirements. The full bundle currently requires glibc 2.44, GLIBCXX 3.4.35 and CXXABI 1.3.13 (consolidated cores require glibc 2.38). Use the built-in system doctor before changing kernel or memory settings.

## Tested games

Historical BC-250 gameplay observations, not guaranteed frame rates. See the [compatibility guide](docs/COMPATIBILITY.md) and release validation reports.

| Game | Historical gameplay observations |
| --- | --- |
| ASTRO BOT | Up to 60 FPS; optional Helix reconstruction. |
| Demon's Souls | Performance mode up to 60 FPS; cinematic mode around 30 FPS, or 60 displayed FPS with FG. |
| Ghost of Yōtei | Performance mode up to 60 FPS; quality and RT modes around 30 FPS, or 60 displayed FPS with FG. |
| Marvel's Wolverine | Performance mode up to 60 FPS; fidelity mode around 30 FPS, or 60 displayed FPS with FG. |

The v0.1.3 release passed 9 fast-core regression tests, a serial archive test, 202 package checks, 283 launcher checks, and 4 updater tests. A real AppImage update and rollback from the installed development v0.1.2 passed in an isolated environment, with test user data preserved. A clean gameplay session with the revised trainer ran for over 12 minutes and exited without a recorded GPU reset or guest exception. The maintainer also successfully tested different trainer actions. Not every individual option or multi-hour endurance is guaranteed. The [source provenance reconciliation](SOURCE-PROVENANCE.md) links the recovered historical build records and verifies matching inherited binary hashes.

## Documentation

[Installation](docs/INSTALLATION.md) · [Graphics & HelixSR](docs/GRAPHICS.md) · [Performance](docs/PERFORMANCE.md) · [Compatibility](docs/COMPATIBILITY.md) · [Troubleshooting](docs/TROUBLESHOOTING.md) · [Build](docs/BUILD.md)

## Credits and licenses

This is a community integration, not the original emulator or reconstruction technology. Credit belongs to the original authors.

- [Original Kyty / InoriRus](https://github.com/InoriRus/Kyty) and [KytyPS5 contributors](https://github.com/KytyPS5/KytyPS5), including nmzik.
- [Superkeka](https://github.com/superkeka/KytyPS5-Native) — native emulator, compatibility and foundational GPU work.
- [MastaG](https://github.com/MastaG/KytyPS5-Native) and [BC-250 kernel contributors](https://github.com/MastaG/linux-cachyos-bc250) — driver, memory, streaming, audio and synchronization improvements.
- [Lonewolf0622](https://github.com/lonewolf0622/HelixSR) — original HelixSR project. Neon — graphics and performance integration; David / dmorazasanchez — integration, testing, launcher and packaging.
- [XeMo / OnlyMoisties](https://github.com/OnlyMoisties/basic-menu-src) — original BasicMenu trainer. The integration is free, open source and retains original offline/version checks. Font credit: Daniel Hepper, based on Marcel Sondaar.
- Community patch authors, including GeeOhGee, TeeKay87, ZiZc3, Criminal, HSgod, idarius, TaPiOn-, k4k0gh0st, deFIATer/czupryneq, OverkillLabs3, Eizovoid, zer0day, Celogamez, Wander, Yharnam, ToKaMaK0 and other contributors. Upstream patch sources include [HEN-Cheats-Collection](https://github.com/TeeKay87/HEN-Cheats-Collection), [VI-Patch](https://github.com/ZiZc3/VI-Patch) and [KytyPS5 Modules](https://kytyps5.github.io/KytyPS5-Modules/). Individual catalog entries preserve their upstream credits.
- [AMD FidelityFX](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK), [Exzap ZArchive](https://github.com/Exzap/ZArchive), [Zstandard](https://github.com/facebook/zstd), [LZ4](https://github.com/lz4/lz4), [Eugenio Segala / MAKO](https://github.com/eugeniosegala/MAKO), SharpEmu frontend, and Valve, AMDGPU/DRM and Linux contributors.

Native emulator: GPL-2.0-only with original Kyty MIT notices; launcher adaptation GPL-2.0-or-later. See [LICENSE](LICENSE), [original MIT notice](LICENSES/Kyty-MIT.txt), and [third-party notices](beta/packaging/THIRD-PARTY.md). AI tools assisted implementation and review; upstream human authors retain their credit.

Donations are entirely voluntary and do not unlock builds, trainer features or priority support. Please also support the original developers.
