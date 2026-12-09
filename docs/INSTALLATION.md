# Installation and host setup

[← Project README](../README.md) · [Documentation index](../README.md#documentation)

## Start here

1. Download the AppImage and `SHA256SUMS` from the published 0.1.1 release.
2. In the download directory, make the AppImage executable and start it.

   ```bash
   chmod +x KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage
   ./KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage
   ```

3. In the launcher, choose **Add Game Folder**. Pick a directory containing `eboot.bin`, a supported archive, or the parent directory of your library. Then select a game and choose **Play**.
4. Start with **Dmorazasanchez**, **Game default** reconstruction, and frame generation **Off**. This gives you a baseline for that game and host. The launcher can close during play and reopen when the game exits.

Once the AppImage is executable, it can also open from a graphical file manager. Use the same AppImage as a non-Steam game's executable when adding it to Steam and leave forced Proton compatibility off. This is a Linux application. Proton is used separately by the optional HLX helper. A compatible Gamescope session supplies its own display environment. The main launch path runs as your normal user.

### Verify or run without FUSE

If you downloaded both containers and the companion files, run the full checksum list. For a single AppImage download, select its line from the same list.

```bash
sha256sum -c SHA256SUMS
grep -F '  KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage' SHA256SUMS | sha256sum -c -
```

If mounting the AppImage fails, use its extract-and-run mode. The TAR offers an extracted directory you can keep.

```bash
./KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage --appimage-extract-and-run

tar -xzf KytyPS5-Native-BC-250-0.1.1-x86_64.tar.gz
./KytyPS5-Native-BC-250-0.1.1-x86_64/AppRun
```

Use the same options shown below with `AppRun` in the extracted directory.

## Host requirements and validation

- **Hardware** is an AMD BC-250 with an x86-64-v3 CPU. Available cores, compute units, VRAM and GTT vary by board and host configuration.
- **Driver stack** is a BC-250-capable AMDGPU/KFD kernel, Mesa RADV, the Vulkan loader, and read/write access to the matching `/dev/dri/renderD*` and `/dev/kfd`. The host supplies GPU queues, memory mappings and synchronization. Newer kernels exposing `amdgpu.bc250_prt_remainder_huge=Y` (`7.3.7-2.481+` / patch `0040`/`0039`) are detected automatically; older kernels remain supported via automatic kept-part remap fallback.
- **Userspace** for the complete package imports glibc **2.44**, GLIBCXX **3.4.35**, and CXXABI **1.3.13**. The consolidated fast and serial cores (and `kyty-zswap-helper` / `kyty-zswap-lease`) themselves import at most glibc **2.38**. Compatibility graphics and reference routes contribute to the higher package floor. The bundle includes .NET and Python.
- **Desktop and input** use the host display, audio and input services. Use X11 or an Xwayland-enabled session for the launcher. DualSense discovery depends on the system exposing the controller to SDL.

Validation used CachyOS BC-250 kernel `7.3.7-2.481-cachyos-bc250` (`bc250-fixes 1-5`), glibc 2.44 and Mesa RADV for GFX1013. The tested board has 40 active compute units, 512 MiB VRAM, 14 GiB GTT, 16 GB swapfile, `zswap.enabled=Y`, and `zswap.shrinker_enabled=N`. The validation report covers package/ABI audits, clean-XDG portability for both AppImage and TAR, launcher self-tests (`201/201`), ACM audio tests (`7/7` async & sync), zswap helper concurrency/recovery tests (`48/48`), and live multi-game regressions run directly from the built `0.1.1` AppImage. [Validation report](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/download/v0.1.1/VALIDATION-0.1.1.md)

## Host preparation and memory

The BC-250 is a shared-memory CPU/GPU system. The board normally has 16 GB of physical RAM; the amount available to Linux and the GPU depends on firmware reservations and the driver. Larger games can require most of that pool. Do not equate GTT addressable capacity with extra physical RAM.

| Item | Recommendation / explanation |
| --- | --- |
| BIOS UMA / VRAM | 512 MiB is the validated configuration. On compatible P3.00 Chipset Menu BIOS, see Chipset → GFX Configuration → UMA Frame Buffer Size. For stock firmware, consult [bc250_memcfg](https://github.com/fanoush/bc250_memcfg) before changing settings. No BIOS flashing is required by this package. |
| BC-250 patched kernel | [MastaG's linux-cachyos-bc250](https://github.com/MastaG/linux-cachyos-bc250) is a relevant source of the required driver patches. Choose a kernel matched to the installed system and retain a working boot entry. |
| GTT | `ttm.pages_limit=3670016` corresponds to 14 GiB with 4 KiB host pages. Insufficient addressable memory can prevent large titles from loading. |
| Compute units | The validation board has 40 active CUs. Other boards can differ; a setting cannot unlock physically unavailable units. |
| GPU clock governor | [cyan-skillfish-governor](https://github.com/filippor/cyan-skillfish-governor) can manage the board's GPU clocks. Use frequencies, voltages and cooling suitable for your own board; no overclock is applied automatically. |
| Swap and zswap | Keep a sensible host memory policy. Dedicated Gaming Mode permits swap by default. On 16 GB boards, Ghost of Yōtei and Demon's Souls with HelixSR and frame generation benefit from enabling the zswap shrinker during play, while heavy streaming titles prefer it off. Version 0.1.1 adds per-game **Auto / Enabled / Disabled** zswap shrinker control backed by an optional, opt-in lease helper (`--install-zswap-helper` / `--uninstall-zswap-helper`) that restores the exact host value on exit, crash, or restart without changing boot parameters. |
| Compositor | A lightweight dedicated session leaves more memory than a full desktop with background applications. Actual savings vary; no guaranteed idle-RAM or FPS figure is claimed. |

### Configure a supported host

First inspect your machine from a terminal in Desktop Mode:

```bash
./KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage --doctor
./KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage --prepare-system --status
./KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage --prepare-system --dry-run
./KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage --install-zswap-helper --dry-run
```

If the driver is appropriate and required settings are missing, review the proposed changes, then run `--prepare-system` with administrator access and reboot. The tool detects known Limine, GRUB, SteamOS and rpm-ostree configuration styles, records its changes, and installs the `kyty-lodhw` helper. Installer detection is not a claim that the 0.1.1 binaries have been validated on every distribution. It does not install a new kernel, flash firmware or set an overclock.

To enable automatic per-game zswap shrinker switching without changing boot parameters or granting broad passwordless root, optionally install the narrowly scoped lease helper:

```bash
./KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage --install-zswap-helper
./KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage --uninstall-zswap-helper
```

| Managed setting | Purpose |
| --- | --- |
| `ttm.pages_limit=3670016` | Target 14 GiB GTT on the validated configuration. |
| `amdgpu.sched_policy=2`, `amdgpu.vm_update_mode=0` | GPU queue and virtual-memory update policy for this native backend. |
| `amdgpu.cwsr_enable=0` | Stock-module setup; patched modules have their own wave-save handling. |
| `amdgpu.bc250_cc_write_mode=3`, `amdgpu.bc250_gfx_eop_events=2` | Patched-driver CU selection and end-of-pipe event path. An enabled parameter does not prove event delivery succeeds. |
| `amdgpu.bc250_gfx_queues=2`, `amdgpu.bc250_mtype_rw=1`, `amdgpu.bc250_tlb_flush_type=0`, `amdgpu.bc250_flush_by_runlist=3`, `amdgpu.bc250_fault_prefault=16` | Additional patched-driver settings, offered only when the running module exposes them. |
| `kyty-lodhw.service` | Optional privileged GPU-register helper, installed separately from ordinary game processes. |
| `kyty-zswap-helper.service` | Optional opt-in per-game zswap shrinker lease service (`--install-zswap-helper` / `--uninstall-zswap-helper`). |

Existing conflicting values are reported for review; do not blindly copy module arguments from another kernel. After reboot, inspect `--prepare-system --status` and `--doctor` again. `--prepare-system --revert` reverses managed changes; reboot afterwards. For manual upstream driver information see [BC-250 AMDGPU notes](https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/blob/v0.1.1/tools/bc250-amdgpu/README.md).

**Other distributions:** older betas were tested on SteamOS, but the complete 0.1.1 package has newer library requirements. The AppImage is not a statically linked universal Linux binary. SteamOS, Bazzite, Fedora and other Arch variants must satisfy the ABI and host-driver requirements; they are not claimed as validated 0.1.1 targets.

## Dedicated PS5 Gaming Mode

The **0.1.1** optional session uses the host's **Gamescope DRM backend**, Xwayland, a private session bus and PipeWire audio instead of the previous standalone Labwc-based Minimal Mode installer. It is separate from Steam Game Mode and from the developer's personal Limine boot entries. The supported installation is through the release itself; no personal paths or existing developer boot configuration are required.

Save all desktop work first: entering the dedicated session closes desktop applications and switches the system session. A compatible host needs Gamescope with DRM, `--expose-wayland`, and `--xwayland-count` support, Xwayland, D-Bus, PipeWire, pipewire-pulse, WirePlumber, polkit and systemd 256 or later with a supported PAM login policy. The installer performs host preflight checks. If these are missing, use ordinary desktop or Steam Game Mode instead.

In **0.1.2**, Dedicated PS5 Gaming Mode defaults to fixed-refresh DRM output (without forcing `--adaptive-sync`) so static launcher GUI input (mouse/keyboard) does not trigger display VRR/LFC re-sync blanking on sensitive HDMI/DP panels. Pass `--adaptive-sync`, `--force-composition`, or `--disable-layers` to `--install-gaming-mode` (or edit `/etc/ps5-minimal/compositor.conf` or `~/.config/KytyPS5-Beta/gaming-mode.conf`) if you want to opt into VRR or adjust Gamescope plane composition.

```bash
./KytyPS5-Native-BC-250-0.1.2-x86_64.AppImage --install-gaming-mode --dry-run
./KytyPS5-Native-BC-250-0.1.2-x86_64.AppImage --install-gaming-mode
```

The installer requires administrator access for system integration. Keep the release in its permanent location. Open the installed PS5 Minimal/Gaming Mode menu entry. During a normal game launch, the controller-first GUI can exit to free resources, a supervisor keeps the session alive, and the launcher reopens when the game exits. Closing the entire launcher or requesting Return to Desktop Mode leaves the session; the health mechanism attempts to restore the desktop on failure. Standalone Gamescope is not a full desktop window manager, and desktop-style Alt+Tab is not guaranteed.

The dedicated session allows swap by default. `--disable-session-swap` is an explicit experimental opt-in; it can increase out-of-memory risk on this 16 GB board. Do not use it as a universal speed setting.

**Recovery:** use Ctrl+Alt+F4 to reach a text console if the installed session cannot return to the desktop, then log in and run `sudo /var/lib/kyty-beta-system/session/ps5-minimal-control desktop`. Use the host's ordinary recovery tools if a kernel/GPU hang prevents switching consoles. After returning to the desktop, `--uninstall-system` removes the managed session/helper and restores backed-up system definitions. It does not remove saves. Re-run `--prepare-system` if you want to reinstall only the helper and managed host presets.
