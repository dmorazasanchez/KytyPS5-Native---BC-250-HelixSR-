# MastaG bc250 and dev/dec17-fg-stall

This branch merges two histories at the December 18, 2026 snapshots.

| Revision | Role |
|---|---|
| `25e839fb83363071e29fd29bae32b9ad36c73cdc` | First parent, MastaG bc250 |
| `bd6c2a810811f5d1928f1ba7d0bebf2d3687fc9a` | Second parent, local dev/dec17-fg-stall |
| `707a345eb4eec05e1aec727de45bad2f583cac67` | Common ancestor |

Before merging, `git rev-list --left-right --count 25e839fb8...bd6c2a810` reported 954 and 165 commits unique by ancestry, including merges. Earlier ports with different commit IDs can implement the same changes. Those counts cannot measure missing functionality or speed.

## How conflicts were resolved

- MastaG supplies the native GPU backend, SafeForms audit, GPU address management, AMM and APR streaming, CPU scheduling, synchronization, audio, KFD and the base for the caches. The local renderer still uses the local PSSR, Helix, frame generation, overlays, live graphics and menu code.
- The PM4 translator dispatches PSSR packets and handles tracker and end-of-pipe completion. AGC and the native shadow renderer carry the commands through to the local upscaler. The stream head reports progress after a bare close before it can block on a wait. This retains the local stall fix from `d61001de1`.
- Direct command reads check GPU readiness and residency. Queued WinMap binds acquire a timeline point at submission. The index tracks the fence through deferred waits. Partial CPU maps roll back, protected aliases retain backing on ejection, and recoverable GPU batches replay in order. An indeterminate GPU completion or failed replay stops execution. Selective KFD flush mode 3 tracks replaced views and sparse mappings.
- The presenter keeps the local fixed 1440p frame generation guides, edge reconstruction, VRR, tiled imports and live switching. It incorporates frame pool growth and free frame selection. Flip-ahead has runtime restrictions when frame generation is active. The two presentation paths have different scheduling and display-buffer lifetimes.
- The packaged selector loads bundled title defaults, including CPU and kernel variants, before individual overrides. Safe Launch and isolated audits skip that import. GTA uses the local Helix/PSSR route and FSR 3 at 4K output. ASTRO BOT PPSA21567 uses FSR 4 Quality with frame generation off. The local config and state roots work with the backend's live switches.
- The launcher and helper use the local wire format. The build combines the fast archive reader with the upstream LZ4 library and converter. The local save transaction handling, overlay lifetime fix, trainer integration and loader patches remain. Decky uses parallel shutdown by default and supports explicit serial shutdown.

## Deliberate exclusions

The alternate Helix/FG implementation, in-process FSR 3.1 upscaler, HUD-less copy path and associated targets are excluded. The local TAA route reads the profile's keep flag instead of the alternate shader hash list. The local build script selects the local Helix helper. The alternate Vulkan helper sources are inactive.

The backend uses MastaG's GEM_VA2 and window batching. The older local K2 and U1 experiments are superseded. Their standalone experimental test sources are outside the configured suite. The launcher no longer advertises U1. Individual optional ports and instrumentation from the two parents are not all active together.

## Verification scope

A Release build with the native upscaler enabled, the archive converter and the .NET launcher were built locally. The focused checks cover the translator, PSSR completion, stream policy, memory, presentation, save transactions, title defaults and launcher. WinMap tests use mocked kernel calls. The selector dry run used a synthetic game entry and the bundled profile. These checks do not establish gameplay stability, image quality, frame pacing or FPS. No game, installation, release or remote push is part of this merge.
