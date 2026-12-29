# Third-Party Licenses & Portable Dependencies (`0.1.2` Additions)

All new features in `dev/0.1.2-20261207` reuse portable, license-compatible libraries and documented system APIs without copying incompatible source code or embedding developer-local paths.

| Component / Dependency | License | Usage in KytyPS5 Native BC-250 `0.1.2` |
| --- | --- | --- |
| **Exzap ZArchive format & C++ library** (`https://github.com/Exzap/ZArchive`) | MIT No Attribution (`MIT-0`) | Archive format spec, C++ reader (`3rdparty/patches/zarchive-fast-kyl4.patch`), and C# `ArchiveConverter.cs` writer/transcoder/verifier. |
| **ZstdSharp** (NuGet package already referenced by `KytyPS5.Launcher`) | MIT | Portable managed Zstd compression/decompression for `.zar` archives in `ArchiveConverter.cs`. |
| **LZ4 (`liblz4.so.1`)** (`https://github.com/lz4/lz4`) | BSD-2-Clause | Portable runtime P/Invoke (`LZ4_compress_default`, `LZ4_compress_HC`, `LZ4_decompress_safe`) for KYL4 (`.lz4`/`.zar`) block compression/decompression. |
| **cyan-skillfish-governor** (`https://github.com/filippor/cyan-skillfish-governor`) | MIT | Consumed solely at runtime via its documented public D-Bus API (`com.cyanskillfish.Governor` over `busctl`/`dbus-send`) and read-only `config.toml` fallback. No governor source code is bundled. |
| **HelixSR** (`https://github.com/lonewolf0622/HelixSR`) | HelixSR Freeware License (HLX FSR 4 MIT + local HLX DLSS builder) | Official release ZIPs downloaded & SHA-256 verified unmodified; `setup/helixsr_setup.py` executed unmodified locally only with explicit user consent for NVIDIA DLSS 310.7.0 (or local `nvngx_dlss.dll`). Generated DLLs are never distributed. |
| **bc250-fixes** (`https://github.com/MastaG/linux-cachyos-bc250`) | GPL-2.0-only | Read-only detection and recommendations in `doctor.py` and `HardwareCentre.cs`; KytyPS5 never mutates host sysctl/tmpfiles/systemd services without separate explicit authorization. |
| **HEN-Cheats-Collection / KytyPS5-Modules** | Community text/JSON patch scripts | Allowlisted read-only upstream patch metadata sources in `PatchUpdater.cs`. No copyrighted game binaries or game data are ever downloaded or bundled. |
| **Historical Reference Notes (`7z2zar`, `Packwright`)** | `7z2zar` (local ref) / `Packwright` (GPL-3.0) | Consulted strictly as historical workflow/UX references for archive conversion and verification concepts; **zero** GPL-3.0 `Packwright` code was copied into KytyPS5. |
| **Python Standard Library (`updater.py`, `doctor.py`)** | PSF License | Zero third-party Python dependencies (`numpy` is only invoked inside HelixSR's own unmodified local setup script if the user requests a local HLX DLSS build). |
