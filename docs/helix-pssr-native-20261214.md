# GTA VI native mfsr2 on base PS5 graphics

This report covers the isolated branch `integration/pssr-native-selective-20261214` from Neon `5a9c243c`, PPSA38500 01.002.001 on BC-250. It updates the open PSSR question in [the input inventory](helix-pssr-inputs-20261213.md) and [the temporal report](helix-temporal-20261214.md). The opt-in changes a loaded copy of one executable. The default and global SoC model are unchanged. Frame generation and live switching were off throughout.

## What was recovered

I searched the local Kyty repositories and branches, prior worktrees and backups, preserved emulator and native-interop logs and the earlier temporal report and runs. `build/native/hits` and `trace-hits` contain search leads. The history includes the legacy decoder in `651ef73a`, mfsr2 work in `02b17af3`, diagnostics including `e2dce05b` and the bridge in `68c0ce0f`. An ABI catalogue, a debug print in source and a test fixture each fall short of frame evidence.

| Title | Family and evidence |
| --- | --- |
| Demon's Souls PPSA01341 01.007.000 | Legacy PSML r2, NID `94iBp3KvIuI`, 0x160 bytes. `~/demons-upscaler-identifiers-20261108/FINDINGS.md` cites the real capture `_Build/native-interop/demons-1007-test.log`. I recovered the historical account and preserved input contract, but could not locate the original per-frame log. It reports 11_11_10 float output, slot 3 unset, slot 6 unresolved. This evidence stays separate. |
| Astro Bot PPSA21567 01.018 | Legacy r1. The preserved November 7 Stage 2 report describes a fault before dispatch. |
| Ghost of Yōtei PPSA26344 02.002 | mfsr2. The same report records initialization and experimental context work, without a real dispatch. |
| GTA VI PPSA38500 01.002.001 | mfsr2, NID `lrJwpLjKXRc`. The earlier header-based layout and static stores established a candidate. The December 14 runs below contain actual per-frame calls. |

The old `selective-20261213-234830` arm still enabled Trinity, rerouted 40 of 44 references and produced zero PSSR packets. The full `pro-linear-1080-20261213-234939` run froze the machine at 27.27 s, with 3115 MiB available, GTT 9589 MiB and PSI 0, before any packet. No cause was identified. The KFD event allocation message also appeared on successful runs. Neither configuration was repeated.

## Why the first patch missed the renderer

All addresses below are RVAs for the 195555354-byte SELF with SHA-256 `f32c890c6adfd788ef3ec01035498dc3a3f4c6d4a93098e321091de68c078772`. The static scan is in `build/native/psml-verified.txt`. The earlier patch left four comparisons in the PSSR methods intact but redirected their callers to base mode.

1. `KernelIsTrinitySoc` at PLT `8f67550` populates `e0e7650`. The mode 5 object at `b3d2b70` uses vtable `a34c440`. Its support method `62e5ee0` loads module 137 and calls mfsr2 Initialize via `4387530`. Success or already-initialized allows bit 0x10. The availability collector `2afc290` combines it with 0x20 and caches the result at `b3d212c`.
2. The startup comparison at `64b103e` gates the support test at `64b1047`. A false result selects mode 6 at `b3d2db0` even if support exists. `64b137c` selects mode 5 and `64b13a6` invokes its init method. Mode reset `64b09ca`, the getter `2993530` and sizing `2afc165` were also among the 40 redirected sites. The old patch therefore selected TAA before it could call the retained methods.
3. The new loader validates the full SELF, mapped code and startup settings before guest entry. It changes the comparison immediate at 22 reconstruction sites, comprising the four methods, four selectors and 14 inlined predicates paired with the support test. The other 22 references, cache, guard and support-bit computation stay intact. The global Trinity query remains false. The PSML exception is confined to mfsr2. The exact list is in `src/loader/gtaPssr.h`.
4. The Performance pin at `62e6bc5` in vtable +0x58 produces 1920×1080 at `d6fabb0/4`. The original +0x60 method `62e6c50` supplies 3840×2160 post size at `d6ff360/4`, checked against display dimensions. The base pool selector at `3e0fb69` and graph bounds check at `8530d97` stay intact. Runtime evidence shows SoC 0, mask 0x30, mode 5 and 11648 pages of 64 KiB, or 728 MiB.
5. The title creates views in `62e6450`. Shared requirements, direct allocation and creation occur at `62e6006/604c/60a7`, then context requirements, allocation and creation at `62e60ed/6132/6189`. The HLE checks 123 and 32 contiguous 2 MiB blocks, separate aligned ranges, exact kernel allocation ownership and type 11. The title's release method `62e6750` releases context before shared storage. Existing generation, first-frame reset, release checks and failed-frame spatial write remain active. SIGTERM does not exercise a graceful context teardown.
6. `62e69d0` uses the title's 32-phase sequence. `62e6c60` constructs the block at rbp−0xb0. The call at `62e7180` goes through `43875a0`, queries space, reserves commands and invokes the import at `438764a` via `8f68b60`. The title advances the command space on success. Only this call supplies the reconstruction inputs.

## Resource use and synchronization

The standard base launcher plan stayed at 12800 MiB direct and 298 MiB flexible. The base control allocated 12433 MiB. PSML added exactly 246 + 64 MiB. The kernel reported 6507 MiB direct and 6236 MiB automatic for 12743 MiB allocated, with 11720 MiB mapped at first dispatch in capture mode and 11637 MiB in the first seven-image run. The 57 MiB arithmetic remainder includes alignment gaps. Host GTT and available RAM are separate measurements.

The v2 R_PSSR packet uses two previously reserved extension dwords for the diagnostic source serial and unmodified reset. The translator checks graphics ring, unconditional execution, barrier availability, mode, dimensions, format, tile, aliasing and metadata before emitting any work. The original 11_11_10 float standard-256B contract remains separate. GTA supplies an uncompressed RGBA16F render target, so relabelling it R11G11B10F would be incorrect.

CB/DB metadata flushes and full barriers precede typed reads. A pack EOP holds the continuation on the CPU. The FSR call completes before the unpack. Mutually exclusive COND_EXEC flags select a typed RGB copy with alpha zero or the existing current-frame spatial fallback. A second barrier and EOP protect imported output and table lifetimes. No early release, synthetic title request, TAA replacement, or second temporal composite is used. The output check compares 64 RGB pixels against the imported image after writeback. It excludes all-zero results and makes no full-image quality claim.

The independent post-process proof comes from the title's 60×34×1 compute dispatch with 8×8 threads, shader hash `d4ef2e03d45f2260`. Its captured code SHA-256 is `27ffbf932e5ae934151e04423065e5f7e96bd6eb73f7e76a6ba6ab8680091298`. It loads s8–23 from user-data pair 2 and samples RGB through s16–23 eight times. The descriptor at word 8 is the exact 3840×2160 format-71 tile-27 guest output. In the first seven-image run, `passes/window-5.jsonl` marker 9262 for source 213 precedes matching dispatch 9325. The final instrumentation checks the live binding synchronously and records a separate GPU tracker point after the unpredicated title dispatch. The observer never modifies the shader.

## Optional exposure image

The helper and emulator share `upscaler/hlxLayout.h`. KHL1 stays at 216/56 bytes with six descriptors. KHL2 uses 248/64 bytes with a seventh R32F image. The receiver checks the exact seqpacket length including truncation, version, count, layout and flags. Descriptor ownership is collected even on a malformed reply. An older helper rejects the new magic. The existing spatial fallback remains available. KHL2 is restricted to this FSR layout with flags 0x49 and no early submission, automatic exposure or NGX path.

The title gives a 1×1 RGBA32F texel. The bridge reads X through the original descriptor into R32F and independently checks the same frame's four components at the pack EOP. A zero, non-finite or non-replicated value selects fallback and resets history. The first observed startup value was zero. This uses the optional exposure field in the local FidelityFX 2.4 API and the [AMD FSR 4.1.2 exposure contract](https://gpuopen.com/manuals/fsr_sdk/techniques/super-resolution-ml/). Pre-exposure stays separate. The FSR-only build calls the official resource adapters for Vulkan and D3D12. Only Vulkan ran here. No proprietary NGX headers were supplied or emulated. The original dual helper was preserved.

## Builds and bounded runs

Worktree-local evidence lives under `build/native/`. The dependency-aware rebuild uses the prior ninja cache at `db4bfc97` read-only, writes new objects and link products locally and checks their depfiles. The final build started with a clean index and worktree at the code revision below. Development runs used incremental builds before the corresponding commit. Their hashes identify the exact tested executables.

| Revision | Change | Emulator SHA-256 |
| --- | --- | --- |
| `d1deec7b` | Selective loader, PSML checks and capture | `d3db59bf533d333b8cf5a83b27d7048113184dbb7624c623421bb5334cb74e5b` |
| `ff960df0` | Captured native views and sample verification | `9410d7978610ff65ce27cf8e976bea8052f6cff47af3862aeee7c2428736e64f` |
| `222b8ef8` | KHL2 and boundary timing | `c77e0dab0e7b435088c8869d25ac21afbb214c4cdd8c9a66021b02c2502f1b22` |
| `1c53e545` | Projection, title read EOP, scene luminance, scanner and verifier | `31fbc457fa6499db6feeb2273c867dd44585d5e8e6b8485c661eaeca57707743` |

The copied shipped helper shared object was `dc136e30cdad8b4c1dcd0b5e6b71e426e6b252816799a7c0afaceb67875e673f`. The two independent FSR-only builds produced `33058a876ea3c7d550d24e4e2fc04e7972e62167203be99d13a16b4cddf94034`. The Vulkan provider DLL was `1e9d28c3f191ba19b0232027f0d8d3a20a057b0cec5b8dd1ea6d3f523488005c`. The helper reports HLX FSR 4 (4.1.2) and 348.7 MiB. The base-budget control used `6cc0661435956628f9127aaafc3763592eb4f7252fc2927d596f963fb225057e`.

Each run had its own runtime, profile, copied save and neutral pad replay. The wrapper rejected Trinity, disabled live changes and used the base 12800 MiB launcher budget. The launcher dry run is separate from the final environment applied by `common/AppDir-test/extra`. The native arms used `KYTY_GTA_PSSR_BASE=hlx-hdr`, `KYTY_NATIVE_PSSR=hlx-hdr`, `KYTY_UPSCALER=hlx_fsr4`, `KYTY_UPSCALE_PRESET=performance`, `KYTY_FRAMEGEN=off`, memory guard on, no output override and no early release. Diagnostics used `KYTY_PSSR_TRACE=1`, `KYTY_NATIVE_UPSCALER_STALL=1` and per-run logging. KHL2 additionally used `KYTY_PSSR_EXPOSURE=khl2` and the private FSR-only helper. The capture arm used `KYTY_GTA_PSSR_BASE=capture` with PSML probe, native GPU disabled and NULL rendering requested. The host still initialized Vulkan resources. The launcher and scripts are local test artifacts.

The watchdog checked other games, KFD processes, available memory, GTT, busy percentage and full memory PSI. It sampled approximately every 150 ms. Native cutoffs were 1850 MiB minimum available, 11300 MiB maximum GTT or full PSI avg10 above 1.0. Sampling allows threshold overshoot. Each run also had a time limit. There is no protection against a host freeze. The two native Helix development runs ended by SIGTERM when PSI rose. The rings were idle within 16 ms. The signal slot message alone was not diagnostic.

| Directory under `build/native/runs/` | Seconds | Min available MiB | Max GTT MiB | Peak PSI full | Evidence |
| --- | ---: | ---: | ---: | ---: | --- |
| `budget-20261214-092054` | 4.38 | 5887 | 7285 | 0 | Discarded selector check, wrong backend |
| `budget-20261214-092112` | 41.06 | 3022 | 10245 | 0.18 | Base allocation control |
| `capture-20261214-092814` | 28.39 | 1492 | 5236 | 4.03 | Two real CPU calls. Pressure stop, no native output claim |
| `native-20261214-093458` | 32.75 | 3900 | 9625 | 1.05 | Stopped during loading, no packets |
| `native-20261214-093558` | 48.15 | 2282 | 11000 | 1.17 | 366 title calls, 365 packets, 147 startup spatial, 217 successful KHL1 frames with sampled output. Helper GPU median 4.1171 ms |
| `native7-20261214-094241` | 45.52 | 2552 | 10888 | 1.37 | 365 packets, 142 startup spatial, 222 successful KHL2 calls, 221 verified outputs. Median GPU 4.1566 ms, median pack through unpack 5.8580 ms, first-call spike 872.36 ms |
| `native7-20261214-095147` | 46.10 | 2423 | 10841 | 0.86 | Clean `1c53e545` (`31fbc457...`), KHL2 FSR4 (`33058a87...`): 338 title/packets, 135 startup spatial, 203/203 success, verified RGB, camera, consumer EOP and `HLX_FFX`. GPU med 4.1483 ms, boundary med 5.8706 ms |
| `native7-20261214-095616` | 181.12 | 2148 | 10987 | 0.90 | Longer `watch-long.py` run (ended naturally exit 0 at 181 s; cause not assumed): 4997 title, 4996 packets, 143 startup spatial, 4852 KHL2 FSR4 success/RGB/API, 4851 camera and consumer EOP. GPU med 4.3545 ms (p95 5.128), boundary med 6.2771 ms (p95 7.9366). Live camera near `0.15->0.05`, FOV `0.8648`, exposure `~173`, HDR peak `135.21` |
| `pssr-dlss-d3d12-20261214-101605` | 25.20 | 5218 | 8145 | 1.01 | Stopped during cold loading on transient PSI cutoff; verified `GtaPssr::Install (hlx_dlss_e)` + trainer `6827/6827` (`install result 0`) |
| `pssr-dlss-d3d12-20261214-101654` | 85.12 | 2019 | 11098 | 0.98 | KHL1 DLSS Model E (D3D12 direct queue, `flags=0xb`, exposure unbound): 1688 title/packets, 1530/1530 DLSS (`1529` RGB/consumer EOP), GPU med **3.3378 ms** (p95 3.4833), boundary med 5.9220 ms, steady 35.06 fps |
| `pssr-dlss-vk-20261214-101921` | 85.07 | 1960 | 11057 | 0.51 | KHL1 DLSS Model E (Vulkan direct queue family 0, `flags=0xb`, exposure unbound): 1661 title, 1660 packets, 1476/1476 DLSS/RGB/camera/consumer EOP, GPU med **4.3290 ms** (+0.99 ms vs D3D12), boundary med 6.4657 ms, steady 34.82 fps |
| `pssr-dlss-d3d12-20261214-102128` | 95.08 | 1982 | 11099 | 0.59 | PSSR-DLSS D3D12 + live PS-menu trainer test (`ReadTime` -> `Noon 12:00` -> `Midnight 00:00` -> `Freeze ON/OFF`): 1798/1798 DLSS, 1797/1797 RGB/consumer EOP, GPU med 3.3393 ms, all 6 trainer actions `result 1` |
| `pssr-fsr4-trainer-20261214-102347` | 33.45 | 3229 | 10337 | 1.35 | Stopped during loading on transient PSI cutoff; verified KHL2 FSR4 + trainer `6827/6827` (`install result 0`) |
| `pssr-fsr4-trainer-20261214-102552` | 95.07 | 2030 | 11006 | 0.74 | PSSR-FSR4 KHL2 + live PS-menu trainer test: 1928 title, 1927 packets, **1767/1767** FSR4/RGB/camera/consumer EOP/API/exposure_bound, GPU med 4.2930 ms, boundary med 6.2491 ms, steady 33.75 fps, all 6 trainer actions `result 1` |
| `pssr-dlss-d3d12-20261214-104857` | 65.04 | 1869 | 11131 | 0.80 | PSSR-DLSS D3D12 (`flags=0xb`) controlled pan + 24 raw PSSR input planes (`520..531` static, `800..811` moving) + matched static/moving 4K dumps: 833/833 RGB/camera/consumer EOP, GPU med 3.3690 ms |
| `pssr-dlss-d3d12-autoexp-20261214-105223` | 62.15 | 1849 | 11127 | 0.69 | PSSR-DLSS D3D12 explicit `KYTY_PSSR_AUTO_EXPOSURE=1` (`flags=0x69` -> NGX `0x4b`, `AutoExposure`): 684/684 RGB/camera/consumer EOP, `auto_exposure=684`, `exposure_bound=0`, GPU med 3.3555 ms |
| `pssr-fsr4-trainer-20261214-105351` | 65.04 | 1918 | 11055 | 0.47 | PSSR-FSR4 KHL2 matched pan + static/moving 4K dumps: 848/848 FSR4/exposure_bound (`847` RGB/consumer EOP), GPU med 4.3211 ms, boundary med 6.2705 ms |
| `manual-pssr-dlss-20261214-105925` | 46.49 | 2204 | 11082 | 1.07 | Pre-fix `e7bc2fee` manual run (no replay, live DualSense + trainer); tripped `psi > 1.0` during `44–47 s` streaming burst |
| `manual-pssr-dlss-20261214-110108` | 47.09 | 2156 | 11140 | 2.36 | Pre-fix `e7bc2fee` manual run; tripped `psi > 1.0` as GTT reached `11140 MiB` (`+464 MiB` burst) |
| `manual-pssr-dlss-20261214-112736` | 120.06 | **2242** | **10808** | **0.51** | Post-fix (`bf81e0d2` source) sustained manual DLSS D3D12 + full trainer + live DualSense (no replay): clean 120 s cap, `304 MiB` PSML scratch demoted, `.zar` page cache `45.2 MiB`, `psi=0.00` steady, `2700+` DLSS frames, `0` failures, `35.48 fps` median |
| `pssr-dlss-d3d12-20261214-113124` | 65.03 | **2223** | **10823** | **0.36** | Post-fix `verify_pssr.py --require-use` DLSS D3D12: `889` title, `888` packets, `737/737` DLSS/RGB/camera (`736` consumer EOP), GPU med `3.3375 ms` (p95 `3.4982`), boundary med `5.8989 ms`, trainer `6827/6827` |
| `pssr-fsr4-trainer-20261214-113238` | 65.12 | **2314** | **10685** | **0.18** | Post-fix `verify_pssr.py --require-use` FSR4 KHL2: `857` title, `856` packets, `707/707` FSR4/RGB/camera/consumer EOP/API/exposure_bound, GPU med `4.1977 ms`, boundary med `6.2552 ms`, trainer `6827/6827` |

## PSSR-to-DLSS extension and NGX exposure audit

Revision `e7bc2fee` extends the guarded native `mfsr2` bridge (`src/loader/gtaPssrInstall.h`) to admit `KYTY_UPSCALER=hlx_dlss_e` alongside `hlx_fsr4` without altering any SELF, budget, preset, Trinity, or FSR4 KHL2 guard. Clean non-dirty final rebuild (`build/native/final-dlss/kyty_emulator`) SHA-256:

- `e7bc2fee` (`kyty_emulator`): `2da180150722bb1ace7960fc2221410501158049fba401746f9e24342bf49b77` (all 5 C++ test suites passed; `NativeGpuPssrBridgeTests` 161 checks passed under ASan+UBSan).
- Preserved prior artifacts unchanged: `build/native/final/kyty_emulator` (`31fbc457...`), FSR-only KHL2 helper `build/native/fsr-final/hlx_server.exe.so` (`33058a87...`), shipped dual-backend KHL1 helper (`dc136e30...`), and integrated trainer `libkerosene_probe.so` (`daa8fe392f8bc38d2b6d7d4d3aad0b36afc204b16ca338e28b9dbfb4b9207256`).

### D3D12 vs Vulkan DLSS on native PSSR (1080p -> 4K, Performance, FG off)

| Backend / Helper | Wire & Flags | Verified Frames | Helper GPU med / p95 (ms) | Boundary med (ms) | Steady FPS (>50 s) | Max GTT (MiB) | Min Avail (MiB) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **DLSS D3D12** (default, direct queue via vkd3d-proton, shipped `dc136e30`) | KHL1 (`0x49` -> NGX `0xb`), exposure unbound | 1530 / 1530 | **3.3378 / 3.4833** | **5.9220** | **35.06** | 11098 | 2019 |
| **DLSS Vulkan** (`KYTYPS5_HLX_BACKEND=vulkan`, direct queue family 0, shipped `dc136e30`) | KHL1 (`0x49` -> NGX `0xb`), exposure unbound | 1476 / 1476 | 4.3290 / 4.4178 | 6.4657 | 34.82 | 11057 | 1960 |
| **FSR 4.1.2 VK** (compute queue family 1, local KHL2 `33058a87`) | KHL2 (`0x49`, 7th `R32F` exposure bound) | 1767 / 1767 | 4.2930 / 4.4908 | 6.2491 | 33.75 | **11006** | 2030 |

### Empirical NGX parameter & exposure findings

- **Live `NGX_PARAM` trace from `helixsr.dll`** (both D3D12 and Vulkan):
  - `helixsr.dll` explicitly queries `get.ptr ExposureTexture` (slot 8) and `get.d3d12 ExposureTexture` (slot 9), both `(absent)` on the shipped KHL1 helper `dc136e30`. It also queries `DLSS.Pre.Exposure` (`1.0`) and `DLSS.Exposure.Scale` (`1.0`).
  - `helixsr.dll` does **not** query any camera plane fields (`FSR.cameraNear`, `FSR.cameraFar`, `FSR.cameraFovAngleVertical`, `FSR.viewSpaceToMetersFactor`); camera planes are validated on Kyty's bridge for parity and telemetry only, not claimed as DLSS inputs.
  - When `IsHDR=1` (`flags=0xb`) and `ExposureTexture` is absent, `helixsr.dll` automatically engages its internal HDR `exposure=auto` mode (both D3D12 and Vulkan). Testing the documented explicit `NVSDK_NGX_DLSS_Feature_Flags_AutoExposure` bit via opt-in `KYTY_PSSR_AUTO_EXPOSURE=1` (`flags=0x69` -> NGX `0x4b`, `pssr-dlss-d3d12-autoexp-20261214-105223`, `684/684` frames) produced equivalent motion metrics (`luma 0.3438 vs 0.3331`, `lapV 0.00953 vs 0.00996`; awning `luma 0.2599 vs 0.2586`, `lapV 0.01625 vs 0.01621`) and identical `3.36 ms` GPU time. Neither mode consumes GTA VI's `1x1` game exposure texture.
- **Exact KHL2 DLSS exposure blocker**: Authorized NVIDIA NGX SDK headers (`beta/hlx-helper/deps/nvngx_dlss_sdk/nvsdk_ngx.h`, excluded from the repository under `LicenseRef-NvidiaProprietary`) are not installed on this host, and NVIDIA's public `NVIDIA/DLSS` GitHub repository distributes the same headers under the proprietary NVIDIA RTX SDK License (`LicenseRef-NvidiaProprietary`), which `beta/SOURCE.md` explicitly excludes from redistribution. Per project policy, no NGX ABI headers were fabricated and no vendor license/build gate was bypassed. Supplying authorized NGX headers under `beta/hlx-helper/deps/nvngx_dlss_sdk/` is the only remaining requirement to bind `NVSDK_NGX_Parameter_ExposureTexture` to the KHL2 7th `R32F` region in a rebuilt dual-backend helper. `ConnectHlx` continues to fail closed if `KYTY_PSSR_EXPOSURE=khl2` is requested with `hlx_dlss_e`.

## Memory residency and PSI stability fixes (`bf81e0d2`)

Earlier manual PSSR-DLSS D3D12 runs (`manual-105925` at `46.49 s`, `psi=1.07`; `manual-110108` at `47.09 s`, `psi=2.36`) and several earlier cold-boot verifier runs (`101605`, `102347`, `104736`, `105052`) tripped the `full PSI avg10 > 1.0` cutoff even with `2.2–5.2 GiB` `MemAvailable`. Root-cause auditing across `/proc/vmstat`, `/proc/buddyinfo`, `watch.csv`, `GemBacking`, `PhysicalMemory`, and `ZArchiveReader` identified four avoidable pressure sources:

1. **304 MiB of pinned, unmapped PSML scratch GTT**: `AllocateDirectMemory` eagerly promoted all `246 MiB` (`shared`) + `64 MiB` (`context`) of type-11 PSML direct memory into 19×16 MiB always-valid GTT GEM BOs (`blocks 778..796`), even though neither GTA VI nor `libPsml` nor Helix ever maps or touches them. Added guarded `Memory::DemoteUnmappedDirectBlocks` (`src/kernel/memory.cpp`, unit-tested in `tests/VirtualMemoryAllocationTests.cpp` `DemotableDirectScratchBlocks`) invoked from `Loader::GtaPssr::CheckStage` only on verified, zero-mapped, caller-owned type-11 direct blocks. Guest-visible direct memory layout (`kShared=123`, `kContext=32`, `used_MiB=12743`) is unchanged; peak GTT dropped by **`-304 MiB`**.
2. **Unbounded `.zar` archive page-cache fragmentation**: Buffered `pread()` reads from the `253.8 GiB` `GTAVIPS5.lz4.zar` archive accumulated gigabytes of 4 KiB file-cache pages, draining `MemFree` and fragmenting 2 MiB buddy pageblocks so 16 MiB GTT BO allocations triggered synchronous direct compaction (`compact_stall`, `allocstall_normal`). `ZArchiveReaderBackend` (`src/common/archive.cpp`) now bounds page cache on large archives (`>= 256 MiB`) with `posix_fadvise(..., POSIX_FADV_DONTNEED)` every `64 MiB` read (`KYTY_ZAR_DONTNEED=0` disables), keeping `GTAVIPS5.lz4.zar` page cache at `~45 MiB` while retaining `ZArchiveReader`'s 16 MiB in-memory decompressed LRU cache.
3. **Proactive AMM demotion before helper spawn**: `InitDevice` (`src/graphics/native_gpu/nativeUpscaler.cpp`) now invokes `Memory::DemoteUnusedAutomaticBlocks(true)` on its background worker before `ConnectHlx` spawns `hlx_server` (`~550 MiB` GTT).
4. **Non-trace per-frame diagnostic overhead**: Per-frame `mfsr2_dispatch` (`src/libs/libPsml.cpp`) and per-frame `pssr_*` / `temporal_done` JSON trace lines (`src/graphics/native_gpu/nativeUpscaler.cpp`) are now gated behind `KYTY_PSSR_TRACE=1` (while preserving frame-1 / state-transition / failure events and 100% `verify_pssr.py --require-use` parity), reducing manual run log volume from `1.6 MiB / 47 s` to `90 KiB / 120 s`.

Clean non-dirty (`dirty=False`) final rebuild at `bf81e0d2` (`build/native/final-pssr-mem/kyty_emulator`):
- **SHA-256**: `6be867daa964fdd4a6a4b01719f9c60574fdf2aff07d98a352d739bb0348d785`
- **Tests**: All 5 standard C++ suites + `VirtualMemoryAllocationTests` (including `DemotableDirectScratchBlocks`) + ASan/UBSan (`NativeGpuPssrBridgeTests` 161/161) passed.
- **Measured impact under exact unchanged watchdog (`MemAvailable >= 1850 MiB`, `GTT <= 11300 MiB`, `PSI full avg10 <= 1.0`)**:
  - Sustained `manual-pssr-dlss-20261214-112736` (120.06 s cap, live DualSense, full trainer, no replay): `min_avail=2242 MiB` (`+392 MiB` margin), `max_gtt=10808 MiB` (`-332 MiB` vs `11140`), `max_psi=0.51` during load and `0.00` steady, `2700+` DLSS frames (`0` failures), `35.48 fps` median.
  - Verified `pssr-dlss-d3d12-20261214-113124`: `737/737` DLSS/RGB/camera (`736` consumer EOP), `min_avail=2223 MiB`, `max_gtt=10823 MiB`, `max_psi=0.36`, GPU median `3.3375 ms`.
  - Verified `pssr-fsr4-trainer-20261214-113238`: `707/707` FSR4/RGB/camera/consumer EOP/API/exposure_bound, `min_avail=2314 MiB`, `max_gtt=10685 MiB`, `max_psi=0.18`, GPU median `4.1977 ms`.

## Integrated offline trainer verification

The existing integrated offline trainer (`trainer/build/libkerosene_probe.so`, SHA-256 `daa8fe392f8bc38d2b6d7d4d3aad0b36afc204b16ca338e28b9dbfb4b9207256`, identical to `AppDir-test/kerosene/libkerosene_probe.so`) was enabled unmodified via `KYTYPS5_KEROSENE_PROBE=1` and `KYTYPS5_BASIC_MENU=1` with its full PS-button menu intact.

- **Zero byte conflict with selective PSSR**: Every run reported `Kerosene probe: runtime identity checks 6827 / 6827` and `Kerosene probe: install result 0`.
- **End-to-end PS-menu UI and scene radiance validation**: Driving the genuine SDL3 menu path (`F10` -> `Story trainer` -> `Time`) on both PSSR-DLSS (`102128`) and PSSR-FSR4 KHL2 (`102552`) executed all 6 trainer actions (`ReadTime`, `Noon 12:00`, `ReadTime`, `Midnight 00:00`, `Freeze ON`, `Freeze OFF`) with `result 1` and zero PSSR resets/errors (`1797/1797` DLSS and `1767/1767` FSR4 `rgb_matches=192/192`):
  - **Evening (`19:29`, `time=1169`)**: title `exposure ~53.8..62.9`, `color ~0.0040..0.0051`, display sRGB mean luma `16.10` (DLSS) / `17.02` (FSR4).
  - **Noon (`12:00`, `time=720`)**: title `exposure` dropped to `0.0061..0.0095`, linear `scene_peak 88..141` (`color 40..103`, `guest 40..108`), display sRGB mean luma jumped to **`145.99`** (DLSS) / **`144.18`** (FSR4) with full sunlit daylight sky and shadows.
  - **Midnight (`00:00`, `time=0`)**: title `exposure` rose back to `38..191`, `color 0.0004..0.0053`, display sRGB mean luma returned to `19.52` (DLSS) / `19.76` (FSR4); `Freeze clock` toggled `0 -> 1 -> 0` cleanly.

## Edge quality investigation (raw PSSR inputs, post-passes, mip bias, and 4K crops)

Following David's report of rough/jagged edges on the new PSSR path, we audited every potential pipeline source empirically without speculative fixes:

### 1. Direct PSSR raw-plane MV, jitter, and depth-color verification (`pssr-dlss-d3d12-20261214-104857`)

Capturing 24 raw `1024x512` `mfsr2` input planes (`color RGBA16F`, `depth R32F`, `motion RG16F`) across static (`id 520..531`, 245,584 textured pixels) and controlled diagonal camera pan (`id 800..811`, `|mv.x| p50=1.1211 px`, `|mv.y| p50=0.1219 px`, 238,070 textured pixels) with Reinhard HDR luma reprojection `prev(x + mv + J_prev - J_cur)`:

| Variant | Static MAE (`520..531`) | Moving MAE (`800..811`) | Conclusion |
| --- | ---: | ---: | --- |
| **`as_sent (+mv, +J)`** | **0.043327** | **0.048707** | Lowest moving error. Static half and flip-Y are slightly lower |
| `zero_mv (0, +J)` | 0.043331 | 0.067036 | Confirms live MVs needed in motion |
| `reverse_mv (-mv, +J)` | 0.044521 | 0.082627 | Confirms current->previous sign |
| `flip_mv_x` / `flip_mv_y` | 0.044247 / 0.043255 | 0.083058 / 0.052729 | Supports `+X` and `+Y` in motion |
| `half_mv` / `double_mv` | 0.043063 / 0.044307 | 0.055053 / 0.069648 | Supports `1.0x` pixel scale in motion (`mv_scale=[1,1]`) |
| `no_jitter` / `opposite_J` | 0.050992 / 0.066736 | 0.054188 / 0.075534 | Confirms exact jitter sign and magnitude |
| `flip_Jx` / `flip_Jy` | 0.059620 / 0.053576 | 0.067028 / 0.061918 | Confirms both jitter axes (`p[8]*-960`, `p[9]*+540`) |
| `jitter_lag (-1)` / `jitter_lead (+1)` | 0.064904 / 0.065131 | 0.073956 / 0.075302 | Confirms exact same-frame jitter sync |

- **MV jitter cancellation**: Static `|mv|` median is `0.0005 px` with `mv / dJ` regression slope `(0.0019, -0.0003)` — jitter is fully cancelled from PSSR motion vectors.
- **Depth-color & pack/unpack alignment**: Depth-to-color edge gradient correlation peaks dead-center at `(dx=0, dy=0)` (`0.00293` static, `0.00159` moving) with symmetric ±1 falloff. `pack` (`copy4/copy1/copy2`) and `unpack` (`copy4_a0`) are exact 1:1 integer texel copies.
- **Post-PSSR passes**: Disassembly of `seq=9332` (`61d90cfa2e845c5b`, 4K tonemapper reading PSSR `0x10737c0000`) and `seq=9347` (`8331313a188faafa`, final 4K display blit) shows each samples its 4K input **once** (plus 1-tap blue-noise dither in `9347`) — no post-PSSR sharpening, CAS, or FXAA aliasing pass.
- **Texture mip bias / LOD**: Auditing all 21 unpatched `e0e7650` (`kSoc`) references confirms none control texture mip bias (they select GPU/system memory budgets, platform strings, and preset tables). Mode-5 vtable `+0x78` (`0x62e7d40`) runs through the vtable with no `kSoc` gate; billboard and awning textures are sharper than TAA with 2x–3.5x lower static frame-to-frame shimmer (`consec_MAE 0.0055..0.0164` vs `0.0137..0.0323`).

### 2. Matched 4K crop comparison (at rest vs previous TAA Helix, and in motion)

| Crop (3840x2160) | Metric | `TAA-DLSS` (`010841`) | `TAA-FSR4` (`011126`) | `PSSR-DLSS 0xb` (`104857`) | `PSSR-DLSS-AE 0x4b` (`105223`) | `PSSR-FSR4 KHL2` (`105351`) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| **wires_text** (static) | `grad / lapV / shimmer` | `0.4186 / 0.01133 / 0.0230` | `0.4266 / 0.01786 / 0.0323` | `0.4115 / 0.01636 / 0.0164` | `0.3564 / 0.01085 / 0.0342` | `0.4376 / 0.01893 / 0.0092` |
| **awning_leaf** (static) | `grad / lapV / shimmer` | `0.3358 / 0.04211 / 0.0159` | `0.3282 / 0.02337 / 0.0137` | `0.3177 / 0.03655 / 0.0066` | `0.2551 / 0.02285 / 0.0269` | `0.3531 / 0.05715 / 0.0055` |
| **wires_text** (moving pan) | `luma / grad / lapV` | — | — | `0.3331 / 0.3411 / 0.00996` | `0.3438 / 0.3521 / 0.00953` | `0.3398 / 0.3728 / 0.02067` |
| **awning_leaf** (moving pan) | `luma / grad / lapV` | — | — | `0.2586 / 0.2224 / 0.01621` | `0.2599 / 0.2236 / 0.01625` | `0.2677 / 0.2715 / 0.04601` |

**Empirical conclusion on rough/jagged edges**:
1. **Linear HDR pre-tonemap contrast amplification**: Direct scanline inspection of `520-0.raw` measured `~3,500:1` linear radiance contrast across a black wire over bright billboard text (`0.00010` vs `0.356`, exposed `0.006` vs `20.65`) and `>20,000:1` at Noon sky silhouettes. Because GTA VI's 4K filmic tonemapper (`seq=9332`) runs *after* PSSR/Helix, partial-coverage anti-aliased linear edge pixels are compressed near display white/yellow, producing harder silhouette cutoffs than post-tonemap SDR TAA (`~50:1` contrast) while delivering crisper 4K text and 4K post-processing.
2. **FSR 4 vs DLSS edge reconstruction**: On high-contrast diagonal wires and backlit foliage (with no PSSR reactive mask, since `mfsr2` passes `particle_mask=null`), **FSR 4.1.2** shows pronounced pixel-block beading and sawtooth edge roughness (`lapV` **2.08x** higher than DLSS on moving wires and **2.84x** higher on moving foliage/awning). **PSSR-DLSS (Model E, D3D12)** reconstructs noticeably smoother, continuous wires and cleaner foliage edges both at rest and in motion while also running `~1.0 ms` faster on GPU.

## Private manual test arms (live DualSense + full trainer)

Staged privately under `build/native/common/AppDir-pssr-manual` (clean `bf81e0d2` binary `6be867da...`; `KYTY_PAD_REPLAY`, `KYTY_NATIVE_GPU_CTL`, `KYTY_PASS_CAPTURE`, and `KYTY_PSSR_TRACE` explicitly unset; live DualSense from frame 0; full integrated offline trainer on PS button; isolated save copies; 1080p -> 4K Performance, 32-phase jitter, FG off, 12800 MiB budget, no Trinity):

- **Recommended default (PSSR -> DLSS D3D12)**: `python3 build/native/watch-manual.py manual-pssr-dlss 600`
- **PSSR -> DLSS Vulkan**: `python3 build/native/watch-manual.py manual-pssr-dlss-vk 600`
- **PSSR -> FSR 4.1.2 (KHL2 explicit exposure)**: `python3 build/native/watch-manual.py manual-pssr-fsr4 600`
- **Stop cleanly anytime**: `touch build/native/stop` (or `Ctrl+C` / normal game exit; watchdog preserves `MemAvailable >= 1850 MiB`, `GTT <= 11300 MiB`, `PSI full avg10 <= 1.0`, and stops only its own child).

## Handoff continuation (afternoon, 2026-12-14)

### Interrupted diff, cleaned and reproduced

Neon's uncommitted diff contained four copies of code that already existed at `e11438d6` in `nativePm4.cpp/.h`, `nativeShadow.cpp`, `nativeUpscaler.h` and `pssrBridge.h`, and inside `nativeUpscaler.cpp`. It could not compile. A byte-identical backup is in `~/kyty/handoffs/neon-opus-20261214-130645/neon.patch`. Those five files were restored to HEAD. The duplicated blocks in `nativeUpscaler.cpp` were collapsed to one copy, leaving only the pre-exposure work. The `.s` sources regenerate `upscalerShaders.h` exactly. The cleaned tree rebuilds to `88e00f856fd0aefd94bdc03d2ee84d8070f5a19492722cbbc9f19e6067c9c145`. That is byte-identical to `build/native/preexp-ab/kyty_emulator`, which ran Neon's three A/B runs, so the cleaned source is exactly the tested source. All five test suites passed.

### Pre-exposure A/B: rejected, kept off the branch

| Run | Mode | Frames, inverse consistency | Result |
| --- | --- | --- | --- |
| `pssr-dlss-preexp1-20261214-120055` | baseline (compensation inactive) | 1670/1670 | reference |
| `pssr-dlss-preexp1-20261214-120301` | 1: pack × exposure, unpack ÷ exposure, `pre_exposure` 1 | 1791/1791 within 0.5% | **DLSS returned mostly-zero output on 178/178 bright frames (exposure < 0.05)**. The noon 4K capture (`flip_2046`) is black with white specks, luma 0.0069 against 0.587 |
| `pssr-dlss-preexp2-20261214-120454` | 2: same scaling plus `DLSS.Pre.Exposure` = exposure | 1735/1735 | correct, but within frame-to-frame noise of baseline on every matched crop (wires, billboard, awning, full frame) at all four trainer captures; +0.03 ms |

The inverse-consistency check only proves that the unpack divided whatever DLSS returned; it says nothing about image validity. Mode 1 is wrong. Mode 2 is a mathematical no-op, because NGX divides the pre-exposure back out. Neither was landed. The cleaned code is preserved on the local branch `wip/pssr-preexpose-ab-20261214` (`33ed8e0a`) for reproducibility.

### NGX exposure-texture binding: blocked by licence

The local NGX headers referenced by earlier helper trees are gone: the `deps/nvngx_dlss_sdk` symlinks under `~/kyty/build/helix-fg-overhead-20261212/` dangle. The NVIDIA RTX SDKs licence (v. March 14, 2024, read from the copy in `~/Downloads/freefg-1.1.3.1/licenses/OptiScaler-third-party/NVIDIA-DLSS-SDK.txt`) states in the RTX Supplement §1: *"the DLSS SDK, NGX SDK and RTX Dynamic Vibrance SDK are licensed for you to develop applications only for their use in systems with NVIDIA GPUs."* The BC-250 has an AMD GPU. Acquiring the SDK to build an exposure-binding helper for this system is therefore outside the licence grant, independent of `beta/SOURCE.md`, which permits independently licensed local headers. Nothing was downloaded, fabricated or committed. KHL1 DLSS and FSR4 KHL2 remain unchanged.

### PSSR frame generation (`8b5f492d`, opt-in)

`KYTY_PSSR_FRAMEGEN=1` together with `KYTY_FRAMEGEN=fsr3` (fixed 2× only) enables the existing FSR 3.1 presenter on the native mfsr2 route. Without it, the loader guard and `TryPssrHlx` still require FG off.

- **Guides.** These are the same-frame PSSR depth and motion through their own descriptors, emitted at the PSSR boundary after the existing CB/DB metadata flushes. They are emitted only when that packet's projection matched (`live_camera`). `mv_scale`, jitter, near/far/FOV and frame time come from the PSSR request, never from the TAA route. Depth flags are reverse/finite. A boundary that falls back to spatial releases its reserved set, so it is never interpolated.
- **HUD-less image.** The pass captures (`native7-*/passes`) show the PSSR route's post chain: tonemapper `61d90cfa…` → 4K 2_10_10_10 scene → `8331313a188faafa` blits it, with blue-noise dither, into the 8_8_8_8 display → `c7603b87…` blends the UI layer (`0xfbe2ae0000`) onto the display. The TAA route's HUD-less hook (`ff9ad696…`) never runs here. The new hook copies the display right after the `8331313a` draw. It checks the layout first: 8_8_8_8 UNORM, standard swap, tile 27, no DCC, one target, and a registered video-out buffer. The copy is therefore exactly the displayed image without UI, dither included.

| Run (`build/native/runs/`) | Config | End | Evidence |
| --- | --- | --- | --- |
| `pssr-fg-dlss-20261214-132626`, `-133231` | 1080 guides/work | PSI 1.02 / 1.05 at 35–37 s, loading | known cold-load transient, no packets |
| `pssr-fg-dlss-20261214-132715` | same | 80 s | **bug found**: `TryPssrHlx` still refused FG (`reason:"settings"` on 1595/1595 packets, spatial only); fixed |
| `pssr-fg-dlss-20261214-133312` | 1080 guides, 1080 work, 4K dumps | avail 1838 at 51.0 s | 267/267 HLX; guide sets 1920×1080 from PSSR; HUD-less pairing 4/4; 2 static dumps with `hudless:1`; generated frame distinct from both real neighbours (MAD 1.55 vs 1.29 real-to-real); FG GPU 1.38 ms |
| `pssr-fg-dlss-720-20261214-133458` | 720 guides (factor 2), 1080 work, pan dump | avail 1768 at 56.4 s, 1 s after dump | 409/409 HLX; pan dump: PSSR vectors 2.2 px/frame (4K); generated frame shifted +0.86 px from the real frame along the same axis (between the two real frames, correct direction); HUD-less slot vs same-frame real: MAD 0.52/255, 97.7% within 3 levels |
| `pssr-fg-dlss-w720-20261214-133710` | 720 guides, 720 work, critical-path trace | avail 1833 at 79.8 s | 1115/1115 HLX (GPU med 3.275 ms); **906/906 generated frames presented directly before their parent real frame**, strict G/R alternation; **60.04 presents/s = 30.10 real + 29.94 generated**; interval p50 16.67, p95 17.13, p99 17.70, max 30.4 ms; HUD-less pairing 600/600; flip pairing 599/600 (first flip); FG GPU 0.84 ms |
| `pssr-fg-off-dlss-20261214-134007` | FG off, new code | 65 s cap | `verify_pssr.py --require-use --require-backend dlss` rc 0: 823/823 DLSS/RGB/camera/consumer EOP, GPU med 3.363 ms, trainer 6827/6827, min avail 2121 |

**Status: FG works and generated frames are genuine, but it is not cleared for sustained play.** Against the FG-off control at the same replay point (~2250 MiB available, `113124`), FG costs about 250–330 MiB of MemAvailable, leaving the steady state at 1885–2020 MiB, only 35–170 MiB above the 1850 MiB floor. The PSSR guide and HUD-less buffer is only 70–97 MB of that. Most of it is the presenter's interpolation images and FSR3 context. Not yet verified: HUD ghosting (no game HUD was on screen in the replay scene; pairing is exact by construction and by count), and VRR (all runs were 60 Hz Fifo; the existing FG path pauses VRR pacing). With 720p working size, generated frames are softer than real ones. FG stays off by default.

### Late memory growth in the 239.74 s manual run

`manual-pssr-dlss-20261214-113827` (FG off) held 2240–2275 MiB available and GTT 10825 from 60 s to 210 s. Between 210 s and 230 s, GTT rose +364 MiB to 11193 and stayed there, as available fell to 1834 MiB. Frame rate fell to ~30 fps in the same window while the player was moving. This is the guest's own 12.7 GiB pool becoming GPU-resident during streaming, not growth in emulator or helper allocations, and nothing in the log points to a leak. It means FG-off play already approaches the floor in long sessions on this 12800 MiB budget, and FG's extra ~300 MiB cannot fit there without first reducing presenter memory or other resident memory.

### Builds and manual profile

- `8b5f492d` clean (`dirty=False`) build `build/native/final-pssr-fg/kyty_emulator`: `fbe7f2db03e725fb61dfcb91a093fdf752e319a793a650c194d6bc601bff2a94`; all suites passed (`NativeGpuPssrBridgeTests` 161/161). The automated FG runs used the same source built from the uncommitted tree, `a51253b307e08ed61bd98d72efdb36ef3d0e290a2da64e1578bb5b70476af0ce` (`build/native/pssr-fg2`, staged in `common/AppDir-pssr-fg`).
- Automated FG arms use `build/native/watch-pssr-fg.py` with arms `pssr-fg-dlss`, `pssr-fg-dlss-720`, `pssr-fg-dlss-w720` and `pssr-fg-off-dlss`. The cutoffs are identical to `watch-pssr.py`; only the FG assertion is relaxed, and only for these arms.
- Manual FG arm (live DualSense, full trainer, no replay or trace, 720 guides/work, strict HUD-less, clean `fbe7f2db`): `python3 build/native/watch-manual-fg.py manual-pssr-fg-dlss 600`. Expect the watchdog to stop it near 1850 MiB once streaming grows. Use it for short visual checks of HUD ghosting and pacing, not endurance. Non-FG manual arms are unchanged.

### Recheck of the motion evidence

`python3 -B tools/live-render-ab/pssr_reproject.py build/native/runs/pssr-dlss-d3d12-20261214-104857` repeats the test with all valid textured pixels above a 0.04 gradient cutoff, 14-pixel margins and a 6-pixel motion bound. This sample differs from the original one. Static MAE over 753,240 pixels is 0.060694 as sent, 0.060331 half scale, 0.060587 flipped Y. In the pan (815,171 pixels), as sent gives 0.063372 against 0.071001 half scale, 0.069291 flipped Y, 0.104257 reversed, 0.073063 without jitter, 0.098298 with opposite jitter and 0.097174/0.098509 with a one-frame lag/lead. The horizontal depth to color edge correlation peaks at zero in both sequences. This supports retaining the title offsets, phase and guides. The result does not establish that the reconstruction looks smooth.
