# Third-party runtime inventory

## Principal project credits

- [Superkeka — KytyPS5-Native](https://github.com/superkeka/KytyPS5-Native): **original main upstream** and core native BC-250 PS5 emulation.
- [MastaG — KytyPS5-Native & BC-250 kernel](https://github.com/MastaG/KytyPS5-Native): BC-250 kernel patches, audio spectral/fold-down fixes, and emulator improvements.
- [Lonewolf — HelixSR](https://github.com/lonewolf0622/HelixSR): **original author of HelixSR**, used through the optional upscaler integration; not developed by this fork.
- [KytyPS5](https://github.com/KytyPS5/KytyPS5): original KytyPS5 emulator code and contributors.

Kyty native emulator and optional `kyty-zswap-helper` / `kyty-zswap-lease` tools (`tools/bc250-zswap/`): GPL-2.0-only, with original Kyty MIT notices. Source and
build/integration records accompany this release. Launcher adaptation: GPL-2.0-or-later.

Official .NET runtime (Microsoft, MIT and its bundled THIRD-PARTY-NOTICES):
https://github.com/dotnet/runtime ; exact archive URL/hash in runtime-downloads.json.

Portable CPython 3.14 (PSF and bundled dependency licenses):
https://github.com/astral-sh/python-build-standalone ; archive metadata/hash in
runtime-downloads.json. Its license files are retained in python/.

SDL2 2.26.5 (zlib), Debian bookworm binary: https://www.libsdl.org/ ; Debian package
metadata is recorded in runtime-downloads.json. The host's SDL3 compatibility
library is deliberately not shipped.

GNU binutils (Debian bookworm), GPL. The main core has the GCC 16 C++ runtime
linked in; the Vulkan driver and the launcher use the host's. For the cores kept
from earlier releases, runtime/libstdcxx/ holds the unmodified libstdc++.so.6 of
GCC 16 (GPL-3.0-or-later WITH GCC-exception-3.1, https://gcc.gnu.org ; notice in
licenses/libstdc++), used only where the host's is older. GNU binutils metadata is recorded
in runtime-downloads.json. https://www.gnu.org/software/binutils/

For optional HLX, install a compatible Proton 11 runtime separately. The HelixSR
3.4.1 input ZIP is imported by the user after SHA-256 verification. The import
selects only the FSR 4 runtime files and their notices. The optional DLSS network
is generated locally and stays in the user data directory.

FFmpeg 5.1.x and its runtime libraries: unmodified Debian bookworm packages,
GPL/LGPL and dependency licenses. Package inventory, exact version and notices
are in runtime/ffmpeg-runtime/. https://ffmpeg.org/ and https://sources.debian.org/ .

Avalonia, SkiaSharp, HarfBuzzSharp and ZstdSharp: resolved package/version inventory
in KytyPS5.deps.json; source repository and license notices are retained where
provided by packages. Launcher source references exact NuGet versions.

The MIT HLX IPC helper source is in beta/hlx-helper. MAKO Renderer 4.6.0 is
GPL-3.0-or-later. Its bundled directory includes the upstream release digest,
source tag and notices. Lossless Scaling requires the user's own DLL.
https://github.com/eugeniosegala/MAKO/tree/render-v4.6.0

The candidate includes no games, console firmware, user saves, DLSS models
or commercial Lossless Scaling DLLs. The exact-source review for several
inherited and reference executables remains pending. See SOURCE-PROVENANCE.md.

PyroWave (Hans-Kristian Arntzen, MIT), the codec of KytyLink's pictures: its header is
part of the emulator, `libpyrowave-shared.so.1` is shipped where it was built (docs/VR.md);
the notice is in `licenses/pyrowave/`. https://github.com/Themaister/pyrowave

NVIDIA NGX SDK headers are excluded from the public repository and source
releases. They must be obtained separately under suitable NVIDIA terms to
build any optional helper that depends on them.

Liberation Serif is used for the contributor odes under the SIL Open Font
License. See LiberationSerif-OFL.txt for the copyright and license terms.

ZArchive (Exzap, MIT-0), Zstandard (BSD-3-Clause as used here), and LZ4
(BSD-2-Clause library) implement direct archive access. Their pinned revisions
and local patches are listed in SOURCE-PROVENANCE.md.

## Optional trainer and patch credits (0.1.2)

BasicMenu is developed by **XeMo / OnlyMoisties**: https://github.com/OnlyMoisties/basic-menu-src. The launcher offers the original v1.1 download after explicit consent, checks its pinned SHA-256 and stores it in user data. The emulator-side adaptation is open source and free of charge. The upstream offline and exact-version checks remain in place. Original trainer credits and terms are at the upstream repository. Vehicle God Mode uses repair only in this adaptation.

See docs/CREDITS-0.1.2.md for community patch and integration credits.
