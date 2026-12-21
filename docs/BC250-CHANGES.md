# BC-250 branch: changes since the beta and dev merge

This branch (`bc250` in MastaG/KytyPS5-Native) starts from dmorazasanchez's beta line (its upscalers and frame
generation) with superkeka's `dev` merged in (`baf8c118`, 2026-11-28). Everything below came after that, most of it
while getting a streaming open-world title (version 01.002.001) to run well on an AMD BC-250 with the
linux-cachyos-bc250 kernels. Contributors: MastaG, Kim Hagen (UnicronNL), erewego, onlinermm, with Claude.

Switches are environment variables (env file `~/.config/KytyPS5-Native/env/<title>`, title defaults in
`beta/title-defaults/`). "Default" means what you get without setting anything.

## Asset streaming (APR / AMM)

| Change | Switch | Default |
|---|---|---|
| The title's files are opened with `POSIX_FADV_RANDOM`: the page cache no longer reads ahead data the title never asks for (disk reads ~1.5x the title's before, ~1x after) | `KYTY_APR_FADVISE=random\|normal\|sequential` | random |
| Reads of the submissions behind a queue's front are issued early; submissions that end in completion signals are passed too | `KYTY_APR_LOOKAHEAD=<n>` | 2 for every title |
| APR read-ahead into the page cache (Kim Hagen) | `KYTY_APR_READAHEAD_MB=32` | off |
| AMM automatic pool: a map takes one free range that holds it (best fit) before gathering pieces. Tile commits were cut into ~4 physical pieces each; the single AMM worker was busy 2.3-3.2 s of every 5 s while driving, now 0.9-1.7 s | - | on |
| Direct memory arena: `KYTY_DIRECT_MEMORY_MB` raises (never lowers) the direct arena; that title asks 121 MiB more than a base console reports (onlinermm, #2) | `KYTY_DIRECT_MEMORY_MB` | 12800 for the open-world title |
| A submission's map commands can share one GPU TLB flush (needs kernel patch 0032 below; the flag is only sent when `/sys/module/amdgpu/parameters/bc250_va_defer_tlb_flush` reads 1) | `KYTY_NATIVE_GPU_VA_BATCH=1` | off |

## GPU mapping and submission

| Change | Switch | Default |
|---|---|---|
| GPU mapping calls return at once; the wait moves to the next GPU submission. Better in play on the BC-250 | `KYTY_NATIVE_GPU_VA_DEFER=1` | on for the open-world title |
| Page-table updates use `AMDGPU_VM_EXPLICIT_SYNC` when the kernel has it (kernel 0030/0031): a remap no longer waits for all of the title's GPU work | probed at start | on |
| On a kernel whose GEM_VA takes no explicit-sync flag, Valve's SteamOS 7.3 GEM_VA2 (amdgpu 3.66+): a mapping call's REPLACE and MAP ops go out as one ioctl with explicit sync. Only probed when the flag probe fails, so the BC-250 kernels never see it | `KYTY_NATIVE_GPU_VA2=0` turns it off | on where available |
| superkeka's SafeForms scan beside the translator, read only (Vad's sk-native-poc) | `KYTY_NATIVE_GPU_SCAN_SHADOW=1` | off |
| A ring's highest finished sequence answers `WAIT_CS` for every earlier one (Kim Hagen) | - | on |
| GPU-only memory (type 11) as write-combined, unsnooped buffers. Dead end for this title: its watchdog asserts | `KYTY_NATIVE_GPU_GARLIC=1` | off |
| Settings the PM4 translator read per draw and per submission (one ~170,000 times a second) are read once: ~4% of the translator thread | - | on |
| GemBacking's lock without timing (plain mutex) | `KYTY_GEM_LOCK_STATS=0` | stats on |

## Threads and waits (Linux)

| Change | Switch | Default |
|---|---|---|
| Event flags wake only the waiters a set releases, in order, each one's clear mode applied before the next (Kim Hagen) | `KYTY_EVENT_FLAG_WAKE_ALL=1` restores wake-all | on |
| Guest waits sleep until signalled instead of waking every 10 ms | `KYTY_GUEST_WAIT_SLICE_US=10000` restores slices | on |
| Guest signals arrive only as host signals; exiting threads stop taking them before their TLS is freed (from nmzik's signal-poll work) | - | on |
| `KYTY_FLIP_RATE=0\|1\|2` overrides the flip rate a title asks for (Kim Hagen) | `KYTY_FLIP_RATE` | title's own (the open-world title defaults to 1; HOME menu "Flip rate cap" toggles it live) |

## Upscaling, frame generation, HDR

| Change | Notes |
|---|---|
| Upscaler profiles: `kytyps5-run.sh` picks a tested profile and its title defaults by itself; a TAA profile for the open-world title (`beta/title-profiles/`, also its US/EU and JP ids) | game TAA, HLX (FSR 4 / HelixSR), FSR 3 FG |
| Merged the beta fork's main through `b37cf543`: HLX profile, render presets as eboot patches (quality 1440p->4K, balanced 1296p, performance 1080p); the run script sets up HLX (HelixSR zip, helper, Proton) by itself | |
| HDR: a title's HDR final composite (`upscale_composite.hdr`; the open-world title's from Vad). The final pass the title actually draws picks the variant. In HDR a profile with only an SDR composite keeps the game's TAA | |
| HLX composite route (the open-world title): the colour copy into HLX clamps each pixel to its 8 neighbours (`despeckle4.s`), since the route skips the title's TAA that averaged away single-pixel noise; fixes black specks on water with HLX FSR 4 / DLSS (lonewolf0622x) | `KYTY_HLX_DESPECKLE=0` turns it off |
| In-game menu: the upscaler and frame generation choice is saved per title (`~/.config/KytyPS5-Native/menu/<title>`) and sticks across restarts (env file > menu > title defaults); the open-world title starts with the game's TAA at native resolution. The menu says when a render resolution change needs a restart | |
| Frame generation HUD-less frame from the title's own composite, so FSR 3 stops interpolating the HUD (minimap, money, prompts); also at output 1080 and at a working height in fixed 2x (onlinermm, #3). SDR only | `KYTY_FRAMEGEN_HUDLESS=0` turns it off |
| Frame generation: at the screen's border, where a source position is off screen, the current frame's own pixel, faded in: a vignette no longer shows as a frame in fast motion | `KYTY_FRAMEGEN_EDGE=0` turns it off |
| Frame generation: a shadow that stays on screen over moving ground (the player's or a vehicle's own) is no longer dragged with the ground's vectors: where the sources disagree and the unmoved pixel agrees better, the current frame | `KYTY_FRAMEGEN_LOCAL=0` turns it off; `strength,lo,hi` tunes it (default `1,0.10,0.30`) |
| Frame generation: the edge of something that stays on screen in front of fast ground (the player on a motorbike) is no longer dragged along as a copy | `KYTY_FRAMEGEN_PG=0` turns it off |
| Frame generation: a steadier shadow mask for the fix above, so fine detail (skyscraper windows) flickers less and shadows get no bright specks | `KYTY_FRAMEGEN_STEADY=0` turns it off |
| Frame generation (FSR 3, fixed 2x): optical flow can read the frame itself at its half-size grid (bilinear, as the copy's blit) instead of a half-size copy made every frame; the FidelityFX Vulkan backend batches its barriers, drops end-of-frame transitions and discards it did not need, and keeps the views of Kyty's depth, motion and HUD-less images (David, a49d9386c and 57616c144) | `KYTY_FRAMEGEN_FLOW_DIRECT=0` turns the first off (on by default); the backend part has no switch |

## Patches and menus

| Change | Notes |
|---|---|
| PS Patch System XML files: `--game-patch <file>.xml`; patch numbers kept as written | |
| `kytyps5-run.sh` installs shipped PS Patch System files on first start (bc250-emulators ships deFIATer's pack, and ZiZc3's VI-Patch v1.7 for version 01.002.001); a local copy in the package's `patches/` wins | |
| Game menu: the patch list fits the screen (smaller rows, the window follows the selection, a scroll bar) | |
| `--addcont-dir=` in the launch options; a missing `.zar`'s folder is found | |

## Audio, logging, diagnostics

| Change | Switch |
|---|---|
| ACM convolution reverb and its FFT run: phone calls and boomboxes were silent (erewego) | - |
| Run a game without logging | `KYTYPS5_LOG=0` |
| A DualSense on Bluetooth can skip the HD-haptics stream (report 0x39, ~47 a second), which makes BlueZ drop the pad after minutes on some adapters (bluez#2431): its haptics then drive the rumble motors and the pad speaker's sound plays on the main output; USB and USB Bluetooth bridges unchanged (capnclaww180, PR #6) | `KYTY_DUALSENSE_BT_HAPTICS=0` |
| The pad speaker port can answer as the controller for every pad except a DualShock 4, as it did for all pads before 23bb9775. PPSA38500 then sends its controller-speaker sounds (phone calls) to that port, and Kyty plays a pad speaker port no pad takes on the main output at the speaker volume. Told there is no pad speaker, the title plays them through its own main mix, which was far too loud with an Xbox pad on a BC-250 | `KYTY_PAD_SPEAKER_PORT=controller` |
| The game's unit (Steam unloaded) runs with `MemorySwapMax=0`: the emulator's own memory (~0.7 GB) is never swapped to disk; swapped heaps, stacks and guest code cost a 0.1-0.25 ms disk read per touch, dozens per frame in the heaviest scenes | `KYTYPS5_SWAP=1` allows swap |
| The AppImage ships what the kytyps5-native-git package does: the HLX upscaler helper (built with Arch's wineg++ against NVIDIA's public NGX headers), the official HelixSR 3.4.1 release zip (complete and unmodified, as its licence asks) and VI-Patch v1.7's PS Patch System file; kytyps5-run finds the HelixSR zip next to itself before `/usr/share/helixsr` (`packaging/appimage/hlx-extras.sh`, CI job appimage) | - |
| Direct present: the log names the video-out format; `KYTY_DIRECT_PRESENT_RGBA_TEST=1` shows R8G8B8A8 buffers as XRGB8888 (colours swapped, measurement only) | test only |

## Packaging

| Change | Notes |
|---|---|
| An AppImage, `KytyPS5-Native-x86_64.AppImage`, built and released by CI on every push to `bc250` (`packaging/appimage/`) | `--doctor` checks the requirements, `--install-helper` installs kyty-lodhw as a service, adds the user to `render` and turns zswap's shrinker off, `--add-shortcuts <folder> [--prune]` adds the folder's games to Steam (collection KytyPS5) with bc250-emulators' syncer; update information for AppImageUpdate |
| CI builds the fork with the native upscaler and frame generation, for x86-64-v3 / Zen 2 (as the kytyps5-native-git package) | |

## Kernel (linux-cachyos-bc250, stable and RC)

| Patch | What |
|---|---|
| 0024-0028 | KFD EOP events, NO_HWS static-VMID TLB flush, TLB flush type knob, KFD VMID flushes over MMIO (from this fork's bc250-amdgpu work) |
| 0030/0031 | `AMDGPU_VM_EXPLICIT_SYNC` for GEM_VA (Natalie Vock's series as Valve carries it, ported to 7.3.6 and 7.4-rc4) |
| 0032 | `AMDGPU_VM_BC250_DEFER_TLB_FLUSH`: a GEM_VA can skip its TLB flush, the next update of the VM pays it; `amdgpu.bc250_va_defer_tlb_flush` (default 1) is the marker and the off switch |

## Measured and ruled out

- The title is GPU-bound on the BC-250: GPU 98-100% busy at native 1440p (2100 MHz), ~30 fps steady.
- Frame "spikes" of 50 ms on the overlay are mostly 60 Hz quantisation of 34-45 ms frames (no VRR: the monitor's
  range is 40-60 Hz, below which the title runs). Camera pans add real 50-67 ms frames: the PM4 translator thread
  goes from 64% to 76% busy and the GPU works ~10 ms more while new content streams in.
- TLB flush storms during pans are real (~280 per slow frame) but not the cause: kernel 0032 with batching removed
  90% of them without better frame times.
- Direct scanout is not possible in HDR (10-bit PQ buffers need a depth-30 X pixmap that gamescope's Xwayland lacks);
  the Vulkan present path costs ~1 ms per frame.
- No gain: snooped vs unsnooped vs VRAM bandwidth (all ~435 GB/s), GPU TLB (92% of PTEs are 2 MiB), memory
  compaction before launch, Low Local Shadows patch, 2230 MHz (rejected), GARLIC.
- Scheduler: scx_lavd preferred over BORE by feel (shorter spikes; BORE ~2 fps more on average).
