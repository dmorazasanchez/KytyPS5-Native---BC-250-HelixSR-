# KytyPS5 Native — BC-250 · 0.1.3

[![Support development on Ko-fi](https://img.shields.io/badge/Ko--fi-Support%20development-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/davidmorazasanchez)

A free, community-built native PS5 emulator frontend for AMD BC-250 Linux systems, based on [Superkeka's KytyPS5-Native](https://github.com/superkeka/KytyPS5-Native) with [MastaG's BC-250 improvements](https://github.com/MastaG/KytyPS5-Native) and optional [Lonewolf's HelixSR](https://github.com/lonewolf0622/HelixSR).

[Downloads](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases) · [Issues](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/issues) · [Credits and third-party notices](docs/CREDITS-0.1.2.md)

## Features

- Native rendering, optional tested BC-250 performance controls, automatic capability detection and fast/serial ZAR and KYL4 archive reading.
- Game-specific graphics profiles, optional HelixSR reconstruction and native FSR 3 frame generation; graphics reconstruction changes apply on restart.
- Controller-first launcher, PS-button graphics/cheat menu, performance overlay, save backups, and Safe Launch.
- Version-checked community patches for supported games and an optional verified original BasicMenu download for its supported title/version.
- SHA-256 verified AppImage updates with rollback; user data and profiles are separate from the application.

## Get started

Download the x86-64 AppImage and SHA256SUMS from Releases; verify the checksum, make the AppImage executable, and launch it. Add a directory or archive containing your own game files. Start with game-native graphics and frame generation off. Optional HelixSR requires its official runtime setup. The launcher includes an Updates page.

CachyOS on BC-250 is the tested target. Other distributions need compatible host Vulkan, kernel and library versions; inspect the release ABI report. No games, console firmware, keys, saves or proprietary reconstruction models are supplied.

## Credits

Thanks to the original Kyty contributors, Superkeka, MastaG, Lonewolf, Neon and all community contributors. **BasicMenu is developed by XeMo / OnlyMoisties**, [original project and terms](https://github.com/OnlyMoisties/basic-menu-src); our optional loader adaptation is public and the original plugin is downloaded from its author. Community patches retain their upstream attribution; see the [full credits and provenance](docs/CREDITS-0.1.2.md).

This project and its optional trainer integration are free; donations are voluntary, not required for access. Use only legally obtained games and offline trainer functionality.
