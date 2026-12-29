# KytyPS5 Native BC-250 0.1.0 candidate validation

The observed host was CachyOS BC-250, kernel `7.3.7-2.469-cachyos-bc250`, glibc 2.44, and Mesa RADV for AMD BC-250/GFX1013. The physical board reported 40 active compute units, 512 MiB VRAM and 14 GiB GTT. Those observations are specific to the validation board.

| Check | Result |
|---|---|
| Launcher configuration and option registry | 189 passed, covering the 187 existing checks and two new KYL4 filename checks. All 121 setting IDs retained. |
| Isolated runtime | AppDir bound read-only at a different path with spaces and Unicode. Clean HOME and XDG directories, UID/GID 12345, network isolated, private home absent, and installed MastaG runtime hidden. Launcher verification, library discovery, native help, settings persistence and XDG writes passed. |
| Host capability probe | BC-250 render node opened, KFD version ioctl succeeded, and DRM binary and timeline sync objects were reported. RADV enumerated GFX1013. GEM_VA2, EOP event delivery and PRT initialization still need evidence from a running game. |
| Archive bytes | Standard ZAR and KYL4 synthetic fixtures with nested roots, compressed and raw blocks, and Unicode filenames. Fast and serial reader SHA-256 values matched the uncompressed executable and metadata bytes for `.zar`, `.lz4.zar`, and `.lz4`. |
| Profile routing | Twelve consolidated routes passed across Dmorazasanchez, MastaG, Superkeka Main and Superkeka Dev. Alternate serial routing, invalid archive handling and the reference restriction on KYL4 passed. |
| Display and tributes | 28 UI checks passed at each of 1920×1080, 2560×1440, and 3840×2160 under headless Labwc/Xwayland. All three ode files match the validated GUI input byte for byte. |
| Launcher interaction | 78 general checks with a generic fixture and 115 general checks with the correction fixture. Dedicated suites passed for Yōtei (95), version-checked correction controls (11), keyboard and DualSense (39), synthetic archive browser and stub launch (10), and session controls (5). |
| Gamescope | A separate headless Gamescope/Xwayland session loaded the launcher and enumerated the connected PS5 controller. |
| Handoff | A stub confirmed launcher exit before runtime startup and automatic reopening, with game arguments and logs retained. |
| Optional HelixSR | The official 3.4.1 ZIP digest was accepted and its FSR files imported. A different file was rejected. DLSS synthesis and title rendering with optional components remain unverified. |
| Binary audit | Per-ELF direct dependencies and symbol versions recorded. The consolidated fast and serial cores import glibc 2.38. The candidate's maximum direct imports are glibc 2.44, GLIBCXX 3.4.35 and CXXABI 1.3.13. |

The archive fixtures contain synthetic bytes only. No commercial game was booted, and the launcher and archive results do not establish gameplay, HDR, VRR, ray tracing or frame-generation stability. Direct Steam and graphical file-manager interaction were not exercised in this pass. The original Beta 16 GUI staging report contains a 143-check general suite and a real-archive library check. The candidate was validated with the synthetic suites listed above.

Binary publication remains on hold while the exact source-to-object mapping and link inputs for the inherited compatibility graphics build are reconciled. The MastaG package build recipe was matched by SHA-256, and the Superkeka Dev reference asset was identified. The legacy HLX fallback strings are overridden by the packaged selector during gameplay. Inherited source file strings remain in executable diagnostics. No other distribution was evaluated.

## Distribution container checks

The renamed AppImage passed all 189 checks both through FUSE and through extract-and-run. The TAR also passed all 189 checks after extraction into a separate directory with spaces and Unicode. Independent extractions verified all 4,501 regular-file hashes in each container. The verified candidate AppImage was 237.8 MiB and the TAR was 281.3 MiB. The optional reconstruction fallback log identified the requested DLSS route and the effective game-native route.
