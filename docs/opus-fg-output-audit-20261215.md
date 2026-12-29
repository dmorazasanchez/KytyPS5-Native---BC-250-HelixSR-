# Opus GTA VI frame generation audit, 15 December 2026

The verified GTA VI paths use the configured Helix output for fixed 2× FSR 3.1 frame generation. The first choice is the default when FG is enabled. Off is available at every supported size.

| Helix output | Default FG | Other FG choice |
| --- | --- | --- |
| 3840 × 2160 | 3840 × 2160 | 2560 × 1440 |
| 2560 × 1440 | 2560 × 1440 | 1920 × 1080 |
| 1920 × 1080 | 1920 × 1080 | None |

There is no 720p FG mode. Unsupported outputs, including 1800p, have no FG choice. A 720p render preset or a 720-line guide or optical-flow image is possible. Those images supply inputs to interpolation. The matrix applies to GTA VI. Other games keep their own quality settings.

## Launch and switching

- Choose the output and native FG mode in the launcher. In a verified live session, **PS button → Upscaling → Frame generation** cycles through Off, full output and the optional reduced height. Left reverses the order. The change lasts for this session. A pending change displays the previous choice.
- The selector accepts an optional exact `KYTY_FRAMEGEN_LIVE_LINES` value on the live route. It strips old working and guide caps. Invalid combinations or an explicit live height on a restart-only launch leave FG off with a diagnostic. The restart-only route uses the full supported output when enabled.
- Live mode-5 PSSR retains its 4K boot requirement. Its transaction can change render preset or backend while preserving the FG choice. TAA supports independent FG changes at the two lower outputs even with live title resizing disabled. The existing profile, helper and runtime checks still apply.
- Changing height first drains pending work and retires the old allocation. The new choice needs three distinct successful generated-then-real presents with matching parent IDs and the selected interpolation dimensions. Mode 5 additionally requires three consecutive verified title frames at the requested backend and render size. A preflight refusal leaves the current selection intact. A failed trial restores and verifies the previous selection, including Off. An unsafe drain or failed recovery stops FG. Unconfirmed GPU resources stay quarantined.

## Dimensions, HUD and pacing

The physical video-out surface may remain 4K. The presenter downsamples when needed and requires the selected 16:9 dimensions for the HUD-less slots, interpolation display, output rectangle and generated image. Depth and motion use the packet render size with integer packing to fit both the profile and interpolation bounds. A missing or mismatched HUD-less frame breaks history. Alternating HUD-less images supply external history at both full and reduced sizes.

| FG | Optical-flow source at divisor 2 | 8 × 8 vector grid |
| --- | --- | --- |
| 2160p | 1920 × 1080 | 240 × 135 |
| 1440p | 1280 × 720 | 160 × 90 |
| 1080p | 960 × 540 | 120 × 68 |

The Vulkan shader and dispatch include the last partial row and bound neighborhood reads to the actual vector grid. Fixed 2× retains the existing VRR path. A pending real frame still follows its generated frame. A stopped or paused generator does not queue a repeat. Repeated presents cannot prove a switch.

## Memory checks

The model covers six native guide and HUD-less sets, FidelityFX resources, presenter images and two generated frames. It includes a 256 MiB overhead allowance derived from [earlier BC-250 observations](helix-pssr-native-20261214.md#pssr-frame-generation-8b5f492d-opt-in). Driver costs remain estimates. For a 1080p render on 4K output the model gives 807 MiB for full FG and 623 MiB for 1440p FG, before applying the existing minimum budget.

Start requires real MemAvailable of at least 900 MiB, at least 640 MiB remaining after the estimated cost, 1024 MiB of GTT margin after allocation and memory PSI full avg10 below 5%. Missing telemetry blocks start. Only preflight can credit the old allocation before a switch. Allocation checks repeat after draining and before presenter creation, using the actual guide packet and accounting for the held native buffer. Steady-state safety floors are 512 MiB available and 768 MiB GTT margin. Sustained pressure also pauses FG. Resume requires stable headroom at the selected height.

## Offline verification

- Built and linked the Linux Release `kyty_emulator` with Clang, Ninja `-j2`, `KYTY_NATIVE_UPSCALER=ON`, portable libm and testing enabled. Recompiled the FidelityFX Vulkan shaders. Checked the four changed C++ translation units with native upscaling disabled using Clang syntax checks.
- Used an ignored, isolated `build/audit` tree because this checkout lacked populated submodules. Used local dependency copies from `unified-v015-20261212`, cached FetchContent sources and prebuilt FFmpeg. Compared the staged FidelityFX edits and CMake file to this worktree. No install or replacement of a deployed build.
- Passed six targeted CTests with one job. These covered `native_fg_quality` (156 checks), `native_pssr_live` (68), `native_gpu_pssr_bridge` (184), `native_gpu_live_resize_guard` (1177), `video_out_vrr` and `gta_render_scale`. The first five also passed serial AddressSanitizer and UndefinedBehaviorSanitizer runs.
- Passed four Python PSSR edge tests, eight selector tests and shell syntax checks. Reassembled the native GPU shaders in isolation and compared the packed header byte for byte.
- Built the .NET launcher in Release with one worker. Ran the launcher's `RuntimeTuningVerification` through an isolated test entry point with temporary profiles, stub executables and the selector in dry-run mode. All 31 checks passed. The package check script was syntax-checked only.

## Remaining verification blockers

No emulator or game was launched for this audit. No runtime evidence was collected for these new sizes. The following still require an authorized gameplay session on the target hardware.

1. Exercise every menu transition in both directions, including Off, repeated switches and PSSR backend or render changes. Compare the native and presenter `framegen_quality` events, allocation generations and same-parent presentation sequence.
2. Check menu fit and responsiveness, HUD edges, dither, camera pans, scene resets and missing-guide recovery at all five combinations.
3. Compare driver allocation measurements, MemAvailable, GTT and PSI over sustained play. Confirm refusal, pause, recovery and rollback without overlapping live resources. Prior low-resolution traces do not establish that full 4K fits.
4. Measure fixed-refresh and VRR frame intervals, real/generated counts, input latency and dropped frames. Offline ordering tests do not establish frame-rate stability.

A release package, full packaged self-check and deployment were outside this isolated build. No saves, system settings or running build were changed.
