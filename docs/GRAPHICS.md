# Graphics, HelixSR and frame generation

[← Project README](../README.md) · [Documentation index](../README.md#documentation)

## Which route a game takes

| Game | HelixSR inputs | Frame generation | Changes in the PS menu |
| --- | --- | --- | --- |
| PPSA01547 01.003.001 | the game's PSSR call | Native-motion, FSR 3, MAKO, LSFG | live |
| Ghost of Yōtei 02.002.000, Marvel's Wolverine 01.001.005 | PSSR on **Auto**; `HelixSR inputs = TAA` for the older route | same; FSR 3 on the older route | live; next launch on the older route |
| PPSA38500 01.002.001 | PSSR with DLSS, Performance, 4K; otherwise TAA | FSR 3; the other methods use the new core (not tested) | live |
| ASTRO BOT, Demon's Souls and other games with a verified profile | the game's TAA or FSR 3 inputs | FSR 3 | next launch |

The main core runs the game's GPU command buffers in place and supports HelixSR and frame generation on PSSR inputs. For the TAA and FSR 3 inputs the package includes v0.1.9's core as a second one. The start script picks it and says so in the log. With the game's own upscaler every game except PPSA38500 uses the main core.

**Automatic** frame generation turns on together with HelixSR. LSFG needs your own `Lossless.dll` and a library built from `tools/kyty-lsfg`. The MAKO model is downloaded only after you accept its license (CC BY-NC 4.0).

## Graphics, reconstruction and frame generation

Three settings describe different parts of the graphics pipeline.

1. **Render resolution** controls the internal rendered image where the title allows it. With an HLX ratio preset, internal rendering is relative to the selected reconstruction output.
2. **Reconstruction output** is the image size produced by the selected upscaler. **Use screen resolution** follows the screen setting. A supported preset can reconstruct at an intermediate size such as 1440p or 1800p before output scaling.
3. **Display resolution and refresh rate** describe the presentation target. The compositor and display decide which output modes, HDR and VRR capabilities are available. Note that Kyty's VRR (`KYTY_VRR`, auto-following Gamescope's `GAMESCOPE_VRR_FEEDBACK`) is host-side flip pacing rather than a guest-reported PS5 VRR mode (so games' in-game VRR toggles remain greyed out). When native FSR 3.1 frame generation is active, Kyty automatically pauses VRR pacing so fixed-rate interpolation ticks run without double-present bursts or dynamic-FG stalls. Opt-in display vblank lead (`KYTY_VBLANK_LEAD_MS`, default `0` ms / Off) is available under **Developer → Presentation and frame pacing** for fixed-rate runs.

For a new title, start with **Game default** reconstruction. This lets the title use its native TAA or reconstruction path. After setup, **Automatic** can select HLX FSR 4 for a compatible title. **HLX / FSR 4** and **HLX / DLSS (Model E)** request specific methods. The launcher keeps the saved selection and reports the effective game-native fallback when a requested component is unavailable. Some resolution and reconstruction changes apply on the next launch.

### HelixSR Vulkan-first architecture (Neon integration)

The release retains the Vulkan-capable HLX IPC helper and the optimized native reconstruction route. The optional helper runs with Proton Wine 11, while Kyty itself remains a native Linux executable. With compatible locally imported HelixSR files, the helper prefers Vulkan, using the Vulkan FSR runtime or the Vulkan-ready DLSS Model E network. A legacy D3D12 route is available where the helper's capability checks require it; otherwise the title can retain its native reconstruction. Do not assume a selected method is active: inspect the startup and helper logs.

Live 0.1.1 testing confirmed native Vulkan HelixSR FSR 4 and DLSS Model E reconstruction with early release/early start hand-off running on AMD BC-250 / RADV GFX1013 with render-resolution motion vectors, depth, temporal jitter, reactive masks, and supplied history-control masks across verified profiles.

### Live graphics changes on BC-250

For the verified PPSA38500 profile (PPSA38500, version 01.002.001, executable hash starting with `f32c890c6adf`), use the PS menu with 4K output and a fixed render preset. Live choices apply to the current session. The title must report a supported render-target pool. Its highest supported live preset is Quality (2560×1440). Resizing can pause presentation for several seconds while the game rebuilds targets.

When starting with Helix and fixed 2× frame generation, you can change the render preset or switch between Helix networks with generation enabled. Kyty suspends interpolation, drains the last submitted work, releases the old guide allocation and stops the helper. It checks the new render buffers and restarts interpolation after Helix completes a frame at the expected size. Switching to Game leaves generation off. Memory pressure or a failed verification can also keep it off.

PPSA38500 defaults to FIFO. The launcher's Developer settings retain Mailbox and separate VRR pacing. Auto follows Gamescope, 0 disables VRR pacing and 1 requests it. On the optimized backend, eligible display buffers use tiled import with direct detile and cached fallbacks. Set `KYTY_PRESENT_TILED_IMPORT=0` to disable the import. DCC import stays off by default.

When fixed 2× FSR 3 starts on the verified 4K live route, interpolation defaults to 2560×1440 with 1280×720 optical flow. The PS menu still offers full-size generation. On a matching 4K swapchain, generated SDR RGBA8 frames can use the paired real frame for high-resolution edges. The final draw accepts coherent motion with depth visibility and color agreement, uses screen coordinates for strong UI, and retains linear enlargement for uncertain coverage. The real frame remains unchanged. Set `KYTY_FRAMEGEN_RECONSTRUCT=0` to compare with the original enlargement. The existing `KYTY_FRAMEGEN_TIMING=1` generator timestamps end before swapchain enlargement.

On the PPSA38500 table composite, Kyty can feed Helix and fixed 2× frame generation from one native depth and motion pass. This requires full-size guides and compatible device depth and motion targets. Reduced guides, linear depth, or an unavailable guide slot retain separate Helix copies. Set `KYTY_HLX_FUSED_GUIDES=0` to compare the separate passes. This setting does not change the network or interpolation resolution.

When the profile requires a matching HUD-free frame and its size matches the interpolation target, fixed 2× alternates two HUD-free images. The previous image is read directly by FidelityFX. The first frame after a gap or history reset primes the pair. Dynamic generation and configurations without matching images keep the SDK history path. With `KYTY_FRAMEGEN_TIMING=1`, the log reports which history path was selected.

### Choosing a render preset

| Preset | How to use it |
| --- | --- |
| Game default / Dynamic | Establish native behavior first; the title controls its render scale when supported. |
| DLAA / Ultra Quality | Higher internal resolution; may leave insufficient memory or GPU time for frame generation. |
| Quality | Typically 2560×1440 internal for 4K on a compatible title profile. |
| Balanced | Typically 2304×1296 internal for 4K on compatible profiles. |
| Performance | Typically 1920×1080 internal for 4K on compatible profiles; a sensible starting point for demanding titles. |
| Ultra Performance | Lower internal resolution where supported; expect more reconstruction artifacts. |

These are profile-dependent choices, not a universal PS5 render-resolution table. A 4K display, a 4K reconstruction output and native 4K rendering are three different things. Frame generation does not increase the underlying simulation rate. The game's render mode, compositor and TV refresh range all affect what is presented.

### Native FSR 3.1 frame generation

The frame-generation route is designed to interpolate using depth and motion from the game rather than just doubling identical images. On a matching, version-checked profile, the release uses resolution-aware working buffers (1080p Performance, 1296p Balanced, 1440p Quality), early temporal guides, a 32-phase camera-jitter option, same-frame history-control input and HUD-less pairing where required. It retains a separate native rendering path and does not promise that every frame will have usable guides.

On a supported profile with a verified executable, the correction menu provides these individual controls (enabled by default in that tuning group):

| Control | Intended effect |
| --- | --- |
| Correction master | Toggles all four corrections together, retaining individual choices; does not switch off FSR 3.1 itself. |
| Screen-edge correction | Reduce artifacts near the boundary of generated frames. |
| Local shadow and vehicle correction | Reduce ghosting around moving shadows and vehicles. |
| Local strength | 0.0–1.0 in 0.1 steps, default 0.5. |
| Character and occluder correction | Reduce artifacts at foreground silhouettes. |
| Temporal shadow stabilization | Reduce flicker between generated frames. |

These are intended corrections, not a guarantee of artifact-free interpolation in every scene. Live 0.1.1 AppImage regressions verified active 2× FSR 3.1 frame generation with zero GPU faults or OOMs on Ghost of Yōtei, Demon's Souls, and ASTRO BOT on kernel `7.3.7-2.481`; multi-hour endurance sessions remain outside formal benchmarks.

In **Upscaling & Frame Generation**, use **Frame Generation → FSR 3 · 2×** on a supported title. The core uses the game's depth and motion to insert a generated frame between rendered frames. **Automatic** can enable it below 50 rendered FPS where supported, and the core can pause it under memory pressure. A 30 FPS render rate with 2× frame generation can present around 60 FPS while the game logic and input still follow its rendered frames.

### Lossless Scaling frame generation

**Fixed 2×** doubles presentation frames. **Adaptive 60 FPS** aims for a 60 FPS presentation target. The two Lossless Scaling modes use the MAKO presentation layer and need a compatible `Lossless.dll` from your own Lossless Scaling installation. Kyty can detect it in a Steam library or import it explicitly:

```bash
./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage --setup-lossless "/path/to/Lossless.dll"
```

Choose one frame generator for troubleshooting. Active Lossless Scaling takes precedence over native FSR 3.1. If its DLL is unavailable, the launcher reports that the requested frame generation is off. Try the game with frame generation **Off** first if you see ghosting, uneven pacing, black screens or memory pressure.

## Set up optional HelixSR

You can play with game-native graphics before setting up anything here.

### HLX FSR 4

1. Obtain the official **HelixSR 3.4.1 ZIP** and a compatible **Proton Wine 11** runtime. Use the Proton `files` directory that contains executable `bin/wine`. [HelixSR 3.4.1 ZIP](https://github.com/lonewolf0622/HelixSR/releases/download/v3.4.1/HelixSR-3.4.1.zip) · [CachyOS Proton](https://github.com/CachyOS/proton-cachyos)
2. Register Proton and import the ZIP. Keep the Proton directory in place because Kyty registers it by path.

   ```bash
   ./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage --import-upscalers \
     --proton "/path/to/Proton/files" \
     --helix-zip "/path/to/HelixSR-3.4.1.zip"
   ```

3. The importer checks Proton Wine's major version and verifies the ZIP hash. It copies the selected Vulkan and DX12 FSR files and notices into your Kyty data directory. Check `--doctor`, choose **HLX / FSR 4** or **Automatic** for a compatible game, then check its launch log for the effective graphics path.

The official ZIP SHA-256 is `31ab3fcee0aa385712c123c6717dc579c60aeaeff40f705dbe91753f96ac46da`. Pass the original release ZIP to the importer. If Proton moves, register its new `files` path. A successful import confirms local file availability. A game launch provides the evidence that the route initialized.

### HLX DLSS Model E

Register Proton and have the same official HelixSR ZIP available. Run this explicit setup from a terminal:

```bash
./KytyPS5-Native-BC-250-0.2.0-x86_64.AppImage \
  --setup-helix-dlss "/path/to/HelixSR-3.4.1.zip"
```

HelixSR can prompt before obtaining NVIDIA components. Its setup generates the network locally and places the result under the Kyty user data directory. The optional desktop shortcut also opens setup in a terminal and asks for the ZIP path. When setup succeeds, choose **HLX / DLSS (Model E)** for the applicable title and restart the game. A game launch does not initiate a network download or substitute FSR 4 for missing DLSS. See the startup log for the recorded fallback if initialization fails.
