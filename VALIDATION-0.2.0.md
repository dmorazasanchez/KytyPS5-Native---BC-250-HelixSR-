# Validation report: KytyPS5 Native BC-250 0.2.0

What was checked, on what, and what was not. Test machine: one BC-250 (16 GB, 40 active compute units, 14 GiB GTT, swap and zswap on), CachyOS, kernel 7.4.0-1.530-cachyos-bc250, Mesa RADV.

## Games

"Played" means longer sessions on the 0.2.0 development line. "Started" means a run of about a minute from the release candidate, as a new user with empty settings.

| Game | Result |
| --- | --- |
| PPSA01547 01.003.001 | Played with HelixSR DLSS on the PSSR inputs, Native-motion and FSR 3 frame generation, cheats and live settings. Longest run 59 minutes without a fault. |
| Ghost of Yōtei 02.002.000 | Played with HelixSR on the PSSR inputs: live switch between FSR 4 and DLSS, live render size, frame generation, cheats, graphics settings. |
| Marvel's Wolverine 01.001.005 | Played with HelixSR on the PSSR inputs, frame generation, live render size, cheats, graphics settings. |
| ASTRO BOT 01.018.000, own upscaler | Started. 60 FPS shown, no errors in the log. |
| ASTRO BOT 01.018.000, HelixSR FSR 4 Quality (1440p to 4K) | Started, second core. Inputs verified after 60 frames, 2,654 frames reconstructed, none failed, about 60 FPS shown. |
| Demon's Souls 01.007.000, own upscaler | Started with the console's full 12,288 MiB. 60 FPS shown, no errors, zswap shrinker on during the run and off again afterwards. |
| Demon's Souls 01.007.000, FSR 3 frame generation | Started, second core. 30 rendered / 60 displayed FPS. |
| Demon's Souls 01.007.000, HelixSR FSR 4 Performance (1080p to 4K) and FSR 3 frame generation | Started, second core, reached gameplay. 30 rendered / 60 displayed FPS. GPU memory peaked at 14,183 of 14,336 MiB; frame generation paused and resumed by itself while the game loaded. |

## Not tested

- **PPSA38500 01.002.001.** It stays on 0.1.9's core with 0.1.9's settings, plus the lock-up fix.
- Games on Ubuntu, Fedora, SteamOS or Bazzite. Only the package itself was checked on the first two.
- Games on kernels without the BC-250 patches.
- PPSA01547 started with HLX FSR 4 instead of DLSS (the live switch was tested), MAKO Program, LSFG.
- Sessions of several hours.

## Systems

| System | glibc | Result |
| --- | --- | --- |
| CachyOS | 2.44 | launcher self-tests passed, games as above |
| Ubuntu 24.04 | 2.39 | launcher self-tests passed, every default core starts |
| Fedora 43 | 2.42 | launcher self-tests passed, every default core starts |

Both other systems ran as containers on the test machine, after installing the libraries named in the [installation guide](docs/INSTALLATION.md#other-distributions). 0.1.9 does not start on either.

## Automated checks

- **Core tests:** 18 of 18 programs passed: audio (convolution reverb, AudioOut2 ports), controllers, archives, save data (memory, dialog, transactions), PSSR bridge and live switching, HelixSR skip notes, frame generation sizes, flip tracing, VRR, live resize guard, stream and lock-up test, shader scan, render sizes, Vulkan detiling on the BC-250. Three more programs test the old command translator, which the new main core no longer has.
- **Start script and tools:** 8 test files passed (selector, pacing, WinMap, MastaG defaults, updater, doctor, HelixSR skip guard, protected fixes).
- **Start settings:** compared with 0.1.9 for 9 titles and 4 routes each on the second core: the same settings, except one memory option in Marvel's Wolverine with the game's own upscaler and frame generation.
- **Package:** 237 checks in `check-package.py`, 299 launcher self-tests on each of the three systems, the ELF import audit, all file hashes, and a scan of every new or changed file for local paths and private data. The older cores are kept byte for byte and contain the paths of their original builds.

## Found and fixed on the way

- The new core has no hooks for HelixSR and frame generation on TAA or FSR 3 inputs, so both would silently have stayed off in games without PSSR. That is why 0.1.9's core is included as a second one.
- The fix for the GPU lock-up after 61 empty stream closes had been lost in a merge. A test now guards it.
- If the safety copy of an existing save cannot be made (a full disk), the save is left alone, as in 0.1.9.
