# Performance and developer reference

[← Project README](../README.md) · [Documentation index](../README.md#documentation)

## Performance profiles

Open **Settings → Performance Profiles** for the global selection. To try a change on one game, open that game's settings. Use **Inspect configuration** for one profile or **Compare profiles** for the settings that differ.

| Profile | What it changes |
|---|---|
| **Dmorazasanchez** | Recommended starting point. Uses the consolidated defaults: block-aware AMM allocation, AMM GTT reclamation, deferred VA sync batching (`KYTY_AMM_VA_BATCH=1`), PS5 CPU thread layout with opt-in RT off (`KYTY_THREAD_LAYOUT=1`, `KYTY_THREAD_RT=0`), and automatic kernel `bc250_prt_remainder_huge` detection. |
| **MastaG** | Uses the smallest suitable contiguous AMM range and requests renderer unbind batching, presentation drain isolation, stream renewal after mapping changes, explicit synchronization and deferred VA completion. The core probes the driver before activating optional paths. Settings supported only by the MastaG reference engine are shown in Developer Settings. |
| **Superkeka Main** | Uses first-fit AMM allocation. Choose **Main** on the Superkeka card and apply it. |
| **Superkeka Dev** | Uses block-aware best-fit AMM allocation. Choose **Dev** on the same card and apply it. |
| **Compatibility** | Uses conservative memory mapping and batching settings, disables GEM_VA2 and deferred VA completion requests, and uses APR lookahead mode 0. |
| **Custom** | Starts with the consolidated defaults and applies your individual strategy choices. |

Both Superkeka variants request a transient per-game no-swap scope where the user session permits it. The system swap configuration stays in place. If the scope is unavailable, the host session policy applies.

A per-game profile can inherit the global configuration. **Restore profile defaults** returns the selected scope to its base strategy values. **Inherit global performance settings** clears the game-specific profile and strategy overrides. The active profile and manual overrides are visible in the launcher. If a driver feature falls back, the selected profile stays saved. Check Developer Settings and the launch log for the effective result.

### How the native backend works

The fork is designed around the BC-250's AMD GPU architecture. The main core runs the guest PS5 command buffers in place (Superkeka's direct backend) and submits them through the native GPU path, using AMDGPU/KFD queues, GEM-backed memory mappings and GPU synchronization. Rendering work and asynchronous compute can use separate hardware queues; guest memory ownership, submission ordering and fence completion still have to be preserved. Native ray tracing, resource mappings and PS5 register handling remain title- and driver-dependent.

The consolidated build integrates selected Superkeka, MastaG and local development changes, not a wholesale replacement with either upstream binary. Major areas include:

- **AMM memory allocation and unbind batching:** reduce redundant work across adjacent mappings; allocation strategy can be changed independently.
- **APR streaming:** retain archive readers/cache, coalesce reads and avoid redundant copies where supported; lookahead and read advice are selectable.
- **GPU submission and synchronization:** explicit VA synchronization, PRT mapping handling, VM-generation tracking, optional GEM_VA2 probing and hardware queue selection. Advanced paths are gated by actual kernel support, and a requested feature can fall back.
- **Audio and controllers:** selected asynchronous ACM, two-level convolution and DualSense changes from MastaG, with title-specific compatibility behavior.
- **Temporal graphics:** version-checked reconstruction, same-frame depth/motion/history inputs, Vulkan-first HelixSR helper and FSR 3.1 integration. These paths preserve the game's own graphics when the replacement interface cannot be verified.

The **Dmorazasanchez profile is a strategy preset**, not an assertion that every integrated feature is faster than every upstream alternative. Profile comparison and separate reference executables are provided so users can measure differences on their own board.

### Developer options and reference engines

- **Kernel capabilities** shows evidence for GEM_VA2, deferred TLB batching, huge PDE remainder (`bc250_prt_remainder_huge` patch `0040`/`0039`), explicit synchronization, EOP, and live zswap shrinker/helper status.
- **CPU and scheduling** exposes **PS5 CPU thread layout** (`KYTY_THREAD_LAYOUT`: PS5 layout / Host split / Off) and **Guest real-time thread priorities** (`KYTY_THREAD_RT`: Off recommended / Opt-in FIFO/RR).
- **AMM and GPU memory management** expose **Zswap shrinker** (`Auto`/`Enabled`/`Disabled`), **AMM GTT unused block demotion** (`KYTY_AMM_DEMOTE`), **AMM resident packing** (`KYTY_AMM_RESIDENT_PACK`), **Split 2 MiB kept-part remap** (`KYTY_NATIVE_GPU_KEPT_REMAP`: Auto / Force On / Force Off), **AMM deferred VA sync batching** (`KYTY_AMM_VA_BATCH`), and **AMM U1 map batching** (`KYTY_AMM_U1`). **APR** controls archive streaming with lookahead modes 0–3 and normal, random, or sequential read advice.
- **Archive processing** exposes **Parallel (Zstd / KYL4)** vs **Compatibility (serial)** readers and per-title **PlayGo** (`playgo` / `KYTY_PLAYGO_HACK`).
- **Reference executables** are separate MastaG and Superkeka Dev routes for technical comparison. Their saves are isolated from the default consolidated route. Superkeka Main is available as an integrated profile. Legacy and reference engines can expose a narrower graphics and archive feature set.
- **Experimental options** include selected GPU-memory and PRT strategies. Keep the profile defaults unless testing a specific feature and reviewing the startup evidence.
- **Ray tracing** is a separate option on supported routes. Patches and cheats are checked against the selected game's identity and version. Keep corrections, patches and performance tests independent so you can identify the source of a change.

## Developer reference

These controls are for testing and troubleshooting, not a list of mandatory environment variables. The runtime selector owns many effective values; a variable set manually can be ignored or replaced by the selected profile. Use **Developer Settings**, **Inspect configuration** and the startup log. An option supported by a reference executable is not necessarily implemented by the consolidated core.

The release records **145 launcher settings**. In addition to library/profile settings, the UI covers screen resolution, HDR policy, fullscreen, FIFO/Mailbox/Immediate presentation, 30/60/120 virtual vblank, GPU choice, overlay, supported native GPU residency/mapping and queue controls, CPU thread layout (`KYTY_THREAD_LAYOUT`) and opt-in real-time priorities (`KYTY_THREAD_RT`), AMM deferred VA sync batching (`KYTY_AMM_VA_BATCH`, `KYTY_AMM_U1`), AMM GTT demotion/resident packing (`KYTY_AMM_DEMOTE`, `KYTY_AMM_RESIDENT_PACK`), split 2 MiB kept-part remap (`KYTY_NATIVE_GPU_KEPT_REMAP`), per-game zswap shrinker (`Auto`/`Enabled`/`Disabled`), per-title PlayGo (`playgo`), reconstruction, frame generation, CPU affinity/nice, console language and user, keyboard/controller mapping, volume, vibration, microphone, patches and DLC paths. Unsupported options may be hidden or ignored for a selected title/backend.

<details>
<summary><strong>Advanced runtime strategy registry — all 42 entries</strong></summary>

The following table is generated from the `runtime-settings.json` registry (shipped with `0.1.1`). Baseline means the registry baseline, not a promise that every title starts with that value. A dash means no common baseline or no supported route declared. MastaG and Superkeka reference options remain scoped to supported engines. Experimental and measurement-only controls can regress stability.

### APR and AMM asset streaming

| Setting | Registry baseline | Allowed values | Registered backends / purpose |
| --- | --- | --- | --- |
| `KYTY_AMM_POOL_POLICY` | `dmoraza` | `dmoraza`, `mastag`, `superkeka-main`, `superkeka-dev` | **dmoraza** — Choose how the emulator reserves pages from the automatic memory pool. |
| `KYTY_AMM_SKIP_RESERVED_UNMAP` | `0` | `0`, `1` | **dmoraza, mastag** — Skip only a fully reserved span; committed memory retains barriers. |
| `KYTY_AMM_RENDERER_BATCH` | `0` | `0`, `1` | **dmoraza, mastag** — Batch disjoint direct-memory runs before releasing owners. |
| `KYTY_AMM_SKIP_PRESENT_DRAIN` | `0` | `0`, `1` | **dmoraza, mastag** — Avoid unrelated host presentation drains on uncached native ranges. |
| `KYTY_AMM_UNBIND_BATCH` | `1` | `0`, `1` | **dmoraza, mastag** — Coalesce adjacent memory owner unbinds. |
| `KYTY_AMM_POOL_FIRST_FIT` | — | `0`, `1` | **dmoraza, mastag** — Use the original first-fit allocator on the MastaG reference core. |
| `KYTY_AMM_FIRST_FIT` | — | `0`, `1` | **dmoraza, superkeka-dev** — Use first fit instead of block-aware best fit. |
| `KYTY_APR_HOST_ARCHIVE` | — | `0`, `1` | **mastag** — MastaG’s host archive read path. The consolidated core has its own archive path. |
| `KYTY_APR_ARCHIVE_CACHE` | `1` | `0`, `1` | **dmoraza, mastag** — Keep archive reader and block cache alive. |
| `KYTY_APR_ARCHIVE_COPY_ONCE` | `1` | `0`, `1` | **dmoraza** — Avoid redundant staging copies. |
| `KYTY_APR_LOOKAHEAD` | `2` | `0`, `1`, `2`, `3` | **dmoraza, mastag** — Starts reads before the game needs them. Mode 3 can also look past waits that are already satisfied. |
| `KYTY_APR_FADVISE` | `random` | `normal`, `random`, `sequential` | **dmoraza, mastag, superkeka-dev** — Buffered file access advice. |
| `KYTY_APR_READAHEAD_MB` | — | `0`, `8`, `16`, `32`, `64` | **None declared** — Optional APR read-ahead. |

### CPU and scheduling

| Setting | Registry baseline | Allowed values | Registered backends / purpose |
| --- | --- | --- | --- |
| `KYTY_EVENT_FLAG_WAKE_ALL` | — | `0`, `1` | **mastag** — MastaG compatibility experiment for event wake order. |
| `KYTY_SAVEDATA_TRANSACTIONS` | — | `0`, `1` | **mastag** — MastaG transaction mode; do not disable for titles requiring rollback. |
| `KYTYPS5_NO_SWAP` | `0` | `0`, `1` | **dmoraza, mastag, superkeka-main, superkeka-dev** — Requests a no-swap scope where supported. Gaming Mode uses its session’s memory policy. |

### Diagnostics

| Setting | Registry baseline | Allowed values | Registered backends / purpose |
| --- | --- | --- | --- |
| `KYTY_GEM_LOCK_STATS` | — | `0`, `1` | **mastag** — MastaG diagnostic lock timing. |
| `KYTY_LOG_STREAMING_TIMING` | — | `0`, `1` | **mastag** — MastaG detailed APR/AMM timing. |
| `KYTY_DIRECT_PRESENT_RGBA_TEST` | — | `0`, `1` | **mastag** — Measurement only; incorrect colors can result. |

### Frame generation

| Setting | Registry baseline | Allowed values | Registered backends / purpose |
| --- | --- | --- | --- |
| `KYTY_FRAMEGEN_HUDLESS` | — | `0`, `1` | **mastag** — MastaG A/B switch for HUD separation. |
| `KYTY_FRAMEGEN_EDGE` | — | `0`, `1` | **dmoraza** — MastaG frame generation screen-edge correction. |
| `KYTY_FRAMEGEN_PG` | — | `0`, `1` | **dmoraza** — Character and occluder correction. |
| `KYTY_FRAMEGEN_STEADY` | — | `0`, `1` | **dmoraza** — Temporal shadow correction. |
| `KYTY_FRAMEGEN_LOCAL` | — | `0`, `0.1,0.10,0.30`, `0.2,0.10,0.30`, `0.3,0.10,0.30`, `0.4,0.10,0.30`, `0.5,0.10,0.30`, `0.6,0.10,0.30`, `0.7,0.10,0.30`, `0.8,0.10,0.30`, `0.9,0.10,0.30`, `1,0.10,0.30` | **dmoraza** — Legacy combined correction strength and thresholds. |

### GPU memory management

| Setting | Registry baseline | Allowed values | Registered backends / purpose |
| --- | --- | --- | --- |
| `KYTY_NATIVE_GPU_PRESPLIT_EXACT` | `0` | `0`, `1` | **dmoraza, mastag** — Presplit partial PRT mappings before replacing them. |
| `KYTY_NATIVE_GPU_PRETOUCH` | — | `0`, `1` | **mastag** — Experimental resident-page touch worker; no proven gameplay gain. |
| `KYTY_NATIVE_GPU_PREP_THREAD` | — | `0`, `1` | **mastag** — Experimental look-ahead translator; upstream observed a stall. |
| `KYTY_NATIVE_GPU_FLUSH_FIRST` | — | `0`, `1` | **mastag** — Experimental earlier graphics delivery. |
| `KYTY_NATIVE_GPU_FLUSH_EACH` | — | `0`, `1` | **mastag** — Experimental additional submissions. |
| `KYTY_NATIVE_GPU_GARLIC` | `0` | `0`, `1` | **dmoraza, mastag** — Experimental GPU-only memory policy; upstream identified compatibility limitations. |
| `KYTY_NATIVE_GPU_KERNEL_PRT_REMAINDER` | `0` | `0`, `1` | **dmoraza, mastag** — Experimental kernel-aware partial-unmap path. |
| `KYTY_NATIVE_GPU_PRETOUCH_KB` | — | `16`, `32`, `64`, `128`, `256` | **mastag** — Size of MastaG's experimental pretouch request. |

### GPU synchronization

| Setting | Registry baseline | Allowed values | Registered backends / purpose |
| --- | --- | --- | --- |
| `KYTY_NATIVE_GPU_STREAM_VM_RENEW` | `0` | `0`, `1` | **dmoraza, mastag** — Close the stream when the GPU mapping generation changes. |
| `KYTY_NATIVE_GPU_VA_DEFER` | `0` | `0`, `1` | **dmoraza, mastag** — Publish VA mappings with deferred synchronization; may regress stability. |
| `KYTY_NATIVE_GPU_VA_EXPLICIT` | `1` | `0`, `1` | **dmoraza, mastag, superkeka-main, superkeka-dev** — Request explicit synchronization where the driver supports it. |
| `KYTY_NATIVE_GPU_VA2` | `1` | `0`, `1` | **dmoraza, superkeka-dev** — Request native capability probe for Valve's array ioctl. |
| `KYTY_NATIVE_GPU_VA_BATCH` | — | `0`, `1` | **mastag** — Share a flush across consecutive AMM mappings using kernel patch 0032. |
| `KYTY_NATIVE_GPU_VM_COMPLETION` | — | `0`, `1` | **mastag** — Alternative VM completion tracking. |
| `KYTY_NATIVE_GPU_VM_UNLOCKED_WAIT` | — | `0`, `1` | **mastag** — Alternative lock-release protocol while waiting for VM updates. |
| `KYTY_NATIVE_GPU_PRT_STRICT_FENCE` | — | `0`, `1` | **mastag** — Alternate PRT fence policy. |

### Presentation and frame pacing

| Setting | Registry baseline | Allowed values | Registered backends / purpose |
| --- | --- | --- | --- |
| `KYTY_FLIP_RATE` | — | `0`, `1`, `2` | **mastag** — MastaG guest override: every vblank, every second, every third. |
| `KYTY_VIDEO_OUT_RESOLUTION` | — | `1080`, `4k` | **mastag** — MastaG override of the reported display resolution; not a reconstruction preset. |

</details>

### Kernel capability evidence

AMDGPU GEM_VA explicit synchronization, deferred mapping completion, PRT remainder handling (`bc250_prt_remainder` / `bc250_prt_remainder_huge`), GEM_VA2 arrays and deferred TLB batching are distinct features. On kernels exposing `amdgpu.bc250_prt_remainder_huge=Y` (`7.3.7-2.481+`, patch `0040`/`0039`), Kyty skips redundant kept-part remaps automatically; older kernels retain the safe kept-part remap fallback (`KYTY_NATIVE_GPU_KEPT_REMAP=1|0` overrides both). The compatibility profile disables VA2/defer requests; other profiles probe support cleanly at startup. Valve GEM_VA2 backport research remains separate future work.

For reproducible comparisons, use the same title/build, save/scene, graphics options, clocks, compositor, storage and archive, change one setting at a time, and record rendered FPS, displayed FPS, frame-time percentiles, memory, streaming behavior and errors. A frame-generation number alone is not a renderer performance result.
