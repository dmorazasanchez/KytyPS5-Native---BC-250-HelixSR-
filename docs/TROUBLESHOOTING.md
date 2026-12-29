# Troubleshooting, saves and recovery

[← Project README](../README.md) · [Documentation index](../README.md#documentation)

## Controller, operation and troubleshooting

- Use the DualSense PS button to open the in-game controls where supported. In the launcher, use the D-pad and confirm/back buttons. On a keyboard, use arrows, Enter and Escape. `F3` opens settings, `F4` opens the library, `F10` opens session controls, and `F11` toggles fullscreen.
- **The launcher fails to start.** Run it from a terminal so you can see the error. Try the TAR's `AppRun` if FUSE mounting fails.
- **The library skips an archive.** Check that the input exists, the mount path is stable, the archive is complete, and its content matches the codec. Try adding it directly. For playback failures, try **Compatibility (serial)** on the consolidated backend.
- **The game fails to initialize graphics.** Run the doctor. Check RADV selection, render-node access and KFD access. Try the **Compatibility** profile or start the launcher with the Safe Launch environment setting below to see whether optional paths are involved. A host without the required AMDGPU/KFD features needs a suitable host configuration.
- **A setting did not take effect.** Check the game-specific profile, the selected executable and its log. Reopen the game after changing startup-only graphics settings. The title, version and capability checks can determine which controls apply.

### Desktop shortcut and Safe Launch

```bash
./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage --install-desktop
KYTYPS5_SAFE_LAUNCH=1 ./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage
```

The desktop shortcut points to the current AppImage location. Run the installer again if you move it. Safe Launch selects the consolidated serial archive reader and disables optional graphics injection for launches in that session. Start the launcher again normally to return to your saved choices.

### Diagnostic commands and optional host preparation

```bash
./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage --doctor
./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage --doctor --json
./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage --collect-report
./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage --install-zswap-helper --dry-run
./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage --prepare-system --status
./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage --prepare-system --dry-run
```

The doctor reads CPU and GPU information, render and KFD access, kernel capabilities, memory and swap, and available session information. `--collect-report` saves a local diagnostic archive. Review it before sharing because logs can contain system details and paths. `--prepare-system --status` and `--prepare-system --dry-run` show the optional managed host presets. Applying those presets requires administrator access and a reboot. `--prepare-system --revert` reverses the managed preset changes. Skip these preparation commands on a correctly configured host.

### Troubleshooting checklist

| Symptom | Start with |
| --- | --- |
| AppImage does not open | Executable permission, terminal error, extract-and-run or TAR. The package needs glibc 2.38 and, on Ubuntu or Fedora, [a few libraries](INSTALLATION.md#other-distributions). |
| Game opens to a black screen or stops loading | `--doctor`, correct AMDGPU/KFD access, GTT capacity, helper status and supported kernel settings. Try Safe Launch; do not assume a particular black screen has one cause. |
| Texture/asset streaming stalls | Try serial vs parallel archive reader with the same archive; verify archive integrity, storage health and available memory. Compare APR lookahead/read advice individually. |
| HLX falls back to game graphics | Verify the title hash, imported HelixSR 3.4.1 files, executable Proton Wine 11, and for DLSS the locally generated network. Check the effective route in logs. A choice made in the PS menu of a game that started with its own upscaler applies at the next launch. |
| Native-motion, MAKO or LSFG runs as FSR 3 | These methods need the game's PSSR inputs: PPSA38500, PPSA01547, Ghost of Yōtei and Marvel's Wolverine. The start log says when FSR 3 was used instead. |
| Out of memory, or frame generation pauses | Close other programs, keep swap and zswap on, install the zswap helper, and lower the output to 1440p. HelixSR at 4K together with frame generation leaves about 150 MiB of GPU memory in Demon's Souls. |
| FG produces ghosting, flicker or low real FPS | Test FG off first; use a lower render preset, reduce other memory use and compare correction toggles individually. Keep only one frame generator active. |
| Controller not recognized | Verify host input permissions and SDL discovery; use a normal user session with working audio/input services. |
| Save not found | Check the selected backend, XDG data directory, title ID and game user ID. Reference engines have separate writable state. Restore from backup only when the game is closed. |
| EOP or VA2 capability unavailable | Read the core's startup probe. Keep the working mapping path instead of forcing unsupported ioctls or driver flags. |

For a useful bug report, include release/version, kernel and Mesa, BC-250 configuration, title ID/version, selected backend, archive reader, render/output size, upscaler and FG state, steps to reproduce and the relevant log excerpt. `--collect-report` creates a local report; inspect/redact private data before sharing. Never upload game files, console keys, firmware or personal saves.

## Saves, updates and offline use

| Location with default XDG paths | Contents |
|---|---|
| `~/.config/KytyPS5-Beta` | Library settings, profiles, and per-game selections |
| `~/.local/share/KytyPS5-Beta/runtime/_SaveData` | Consolidated game saves |
| `~/.local/share/KytyPS5-Beta/reference-runtime` | Per-reference writable game data |
| `~/.local/share/KytyPS5-Beta` | Patches, auxiliary data and optional graphics imports |
| `~/.cache/KytyPS5-Beta` | Archive metadata and artwork cache |
| `~/.local/state/KytyPS5-Beta` | Launch logs and diagnostic state |

The active XDG variables override these defaults. To update, quit the launcher and replace the AppImage or extracted directory. Keep the XDG directories to retain your choices and saves. The launcher, library and core work offline with local game data and an already configured host. Optional setup is separate.

### Backup and removal

Before upgrading, copy the consolidated `_SaveData` directory, any reference-runtime saves you use, and configuration profiles while games and the launcher are closed. Preserve the same XDG paths and game user identity. Keep an older verified AppImage for rollback. To remove desktop shortcuts use `--install-desktop --remove`; to remove managed system integration use `--uninstall-system` and `--prepare-system --revert` as applicable. Return to desktop before uninstalling a dedicated session. Do not delete the data directories unless you explicitly want to delete saves and settings.
