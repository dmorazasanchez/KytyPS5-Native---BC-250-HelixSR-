# ammbench

Microbenchmark of how KytyPS5-Native maps and unmaps PPSA38500's streamed direct memory on the host, so that mapping
strategies can be compared without running the game. One C file, no dependencies.

    ./build.sh                      # cc -O2 -g -std=gnu11 -pthread ammbench.c -o ammbench -lm
    ./ammbench --selftest           # aliasing and final-state checks, every strategy
    ./ammbench --probe              # what this kernel allows on a view of the backing
    ./ammbench --strategy all --runs 6 --quiet
    ./ammbench --trace KYTY_TRACE --strategy baseline,lazy,revive --revive-max-mib 1536 --runs 6 --quiet
    ./ammbench --trace KYTY_TRACE --strategy baseline,lazy,revive --pace trace --runs 3 --quiet
    ./ammbench --trace KYTY_TRACE --strategy baseline,ammwin --ammwin-flush zap --runs 6 --quiet   # needs /dev/ammwin
    ./ammbench --trace KYTY_TRACE --backing winmap --runs 6 --quiet        # needs a kernel with patch 0044

It replays a trace of direct maps (default `/dev/shm/amm-drive-maps.txt`; formats below) against a pool, issues for each map and unmap the syscalls Kyty issues, and reports what that costs the mapping
thread and the other threads of the process.

## What is modelled, and from which source

| Model | Kyty source (kyty-dev) |
|---|---|
| Pool = 16 MiB blocks, one always-valid GTT buffer each, created at first use: `GEM_CREATE` (16 MiB, 2 MiB alignment, `AMDGPU_GEM_DOMAIN_GTT`, `AMDGPU_GEM_CREATE_VM_ALWAYS_VALID`), then `GEM_MMAP` for the DRM mmap offset | `gemBacking.h` `CreateBlockBo`, `BlockSize`, `PromoteBlockUnlocked` |
| A map is split at block boundaries into pieces | `ForEachBackingPiece` |
| CPU view of a piece (`--view-map kyty`, default for gem): `mmap(NULL, 16 MiB, MAP_SHARED, drm_fd, offset)` of the whole block, `mremap(piece, MREMAP_MAYMOVE\|MREMAP_FIXED, guest VA)`, `munmap` of the head and of the tail: up to 4 syscalls | `MapBoPiece` (an always-valid buffer has no dma-buf and its DRM offset maps from the buffer's start only) |
| CPU view of a piece (`--view-map direct`, default for memfd): one `mmap(MAP_SHARED\|MAP_FIXED)` at the file offset | `MapView` for blocks still in the memfd; `memoryAddressSpace.inc` `MapView` without GEM |
| GPU bind (`--gpu-va`): one `GEM_VA` `AMDGPU_VA_OP_REPLACE` per piece, flags READABLE\|WRITEABLE\|EXECUTABLE plus `AMDGPU_VM_EXPLICIT_SYNC` (bit 10, bc250 kernel patch 0031) where the kernel takes it, fence on a timeline syncobj where the kernel has the 6.16 fields | `BindView`, `VaReplace`, `VaOp`, `InitVaTimeline`, `InitVaExplicit` |
| The title's map does not wait for the page-table update (default); `--gpu-va-wait` waits up to 50 ms after each map | `VaSync` with `KYTY_NATIVE_GPU_VA_DEFER` on (default) / `=0` |
| Unmap: `mmap(PROT_NONE, MAP_PRIVATE\|MAP_ANON\|MAP_FIXED)` over the range, then one `GEM_VA` REPLACE of the range to `AMDGPU_VM_PAGE_PRT` (CLEAR without explicit sync) | `UnmapRun`, `UnmapViewPreservePlaceholder`, `UnbindView` |
| PRT over the guest window before the first map | `InstallPrtNet` |

Not modelled: Kyty's locks and tables (`m_lock`, view map, mapping index), the PRT pre-splits of kernels without
`amdgpu.bc250_prt_remainder`, the kept-window remap of `UnbindView`, `KYTY_NATIVE_GPU_VA_BATCH`, the unbind batch
that merges adjacent unmaps of one command buffer, block promotion from the memfd (the copy), demotion, carves,
KFD queues and any GPU work. Times are therefore lower bounds of the in-game phases.

## Trace

One operation per line, hex with or without `0x`; lines that do not parse are skipped.

    va size dmem          a map (the map-only format)
    M va size dmem [t_us] a map
    U va size [t_us]      an unmap
    B n [t_us]            the end of a command buffer that held n map commands
    # pool base size      direct memory given to the AMM pool (any other # line is a comment)

`t_us` is the time of the line in microseconds, decimal. This is what Kyty writes with
`KYTY_AMM_TRACE_FILE=<path>` (bound `KYTY_AMM_TRACE_MAX_LINES`, default 4000000; logging only; MastaG's and
Etisare's builds, not the direct backend's core of 0.2.0): one `M` per
contiguous piece of direct memory mapped inside the AMM window, one `U` per direct view unmapped there, one `B`
per completed command buffer. A map over mapped addresses has no `U` line in that trace.

`# pool` lines set the pool (lowest base to highest end) unless `--pool-base` or `--pool-size` is given. With `B`
lines the batch strategies flush at each of them and `--cmdbuf` is not used (`--flush-every` still bounds the
queue). `--pace trace` replays every line at its recorded time, `--speed X` times as fast; a line that runs more
than 1 ms late is counted (`pace_late`, `pace_lag_max_ms`): the model is then slower than the recording, and
shootdowns per second are no longer comparable with a run that kept pace. Without `--pace trace` the trace runs
flat out (or at `--rate`).

Maps whose `dmem` range is not inside the pool (`--pool-base`, `--pool-size`) are left out, and so are `U` lines
that lie outside the address window the remaining maps span. `--limit N` counts lines of the file.

With at least one `U` line no unmaps are synthesized and `--evict-ahead` is ignored. A `U` unmaps every live
mapping inside its range; a mapping that sticks out is cut and keeps the rest (`splits`). A `U` over nothing mapped
is counted (`unmap_nothing`). A map over a live mapping replaces that part, as an mmap over it would
(`implicit_unmaps`); a map of pool pages that are still mapped elsewhere is counted (`trace_aliases`) and mapped.

Without `U` lines the unmaps are synthesized. Before each map the tool unmaps every live mapping that overlaps its address range
or holds any of its pool pages (the whole original mapping). `--evict-ahead N --evict-free-mib X` also unmaps
the N oldest live mappings as one batch whenever less than X MiB of the pool is free. The live set of the default
trace peaks at 4044 MiB of 6236, so X must be above 2192 for it to act (X = pool size minus the live set wanted).

## Strategies (`--strategy`)

| Name | On unmap | On map | Read of an unmapped guest address |
|---|---|---|---|
| `baseline` | placeholder mmap | fresh view | faults (strict) |
| `lazy` | nothing; the view stays (bounded table, `--stale-max`, oldest gets its placeholder) | fresh view over the old one | returns pool data until the address is mapped again or evicted from the table |
| `batch-zap` | view stays, range queued; the queue is flushed by one `process_madvise(MADV_DONTNEED)` (`--flush-every K` unmaps at the latest, and at each command-buffer end `--cmdbuf R`) | fresh view; over a queued range either straight (`--zap-on-map over`) or after a `madvise` of that range (`flush`) | always possible: before the flush through the live PTEs, after it the file mapping simply faults the pages in again |
| `batch-munmap-coalesce` | view stays, range queued; at the flush the ranges are sorted, adjacent ones merged (`--span-gap-kib N`: also across gaps that hold nothing live) and each run gets one placeholder mmap | fresh view | possible until the flush, strict after it |
| `no-placeholder` | `mprotect(PROT_NONE)`, the view and its PTEs stay | `mprotect` back when the same pool pages return to the same address, otherwise a fresh view | faults (strict) |
| `populate` | as baseline | view mapped with `MAP_POPULATE` (or `MADV_POPULATE_WRITE` after the mremap of the kyty path) | faults (strict) |
| `view-move` | each piece's view is moved back to a parking arena with `mremap(MREMAP_MAYMOVE\|MREMAP_FIXED)`, then the placeholder mmap | the parked view is moved to the guest address with one `mremap`; its PTEs come along, so recycled pool pages do not fault again | faults (strict); see the hole note below |
| `revive` | nothing: the range goes into a soft-free cache with its CPU view, its GPU binding and its pool pages (`--revive-max-mib`, default 1536; past the bound the oldest range gets the real unmap: placeholder mmap, GPU unbind, pages back to the free list) | a map of an address range that is exactly covered by cached ranges takes them back with no syscall; otherwise cached ranges it partly overlaps are evicted, pool pages come from the tool's own lowest-fit free list (the trace's `dmem` is ignored), and the map is a fresh view | returns the range's own old data until it is evicted; never another mapping's data, since the pages are not handed out while cached |

Every run ends with the same check: after a final flush, `/proc/self/maps` must show each live mapping at the right
file offset and everything else in the window PROT_NONE (`verify=ok`).

`view-move` notes. One view exists per pool page and travels between its home in the parking arena and a guest
address; a second simultaneous mapping of the same pages (an alias) gets a fresh view. While a view is out, its home
is an unmapped hole, and between the mremap back and the placeholder mmap the guest range is a hole for a moment.
The first version of this tool kept the arena where the kernel had put it and crashed in the full trace: malloc's
mmap landed in a hole and the next mremap replaced it. The arena now sits at a fixed address just below the guest
window, where unhinted mmaps do not land in practice; `--park-guard` covers each hole with a PROT_NONE mapping
(one more mmap per map). GEM views never merge (VM_PFNMAP|VM_IO), so a range that was cut before is several VMAs:
the tool tries one mremap for the range (Linux 6.17 can move several VMAs in one call) and falls back to one per
piece; `--assume-no-merge` forces the piece-by-piece path on memfd to see that cost.

`revive` notes. The guest only sees addresses, so the emulator may choose the pool pages behind them; this strategy
models that choice and therefore does not use the trace's `dmem` column. A map that returns to a cached range
shows the old contents, which is allowed where fresh memory is undefined. When the free list has no extent for a
map, the oldest cached ranges are evicted until it has (`revive_evict_pool`); when nothing cached is left the map
is placed in pieces (`revive_frag_allocs`), and when the pool is full of live mappings the oldest live one is
unmapped (`revive_forced_unmaps`: only with synthesized unmaps or a wrong `--pool-size`). Eviction time counts in
the unmap that pushed the cache past its bound or in the map that needed the pages. Reported: `revive_hits`,
`revive_hit_rate` (maps served from the cache / all maps), `revive_hit_mib_rate` (the same by size),
`revive_evict_bound|pool|overlap`, `revive_cache_peak_mib`. With a map-only trace the unmaps are synthesized
right before the map that needs them, so the hit rate says nothing about the game
(`revive_hit_rate_meaningful=0`, and a warning); such a run only tests the mechanics. The cached ranges keep their
GTT pages and GPU page-table entries: the bound is the cost in memory.

Ruled out without a model:
- One persistent view per block plus indirection: the guest address is fixed by the title.
- `MREMAP_DONTUNMAP` to copy a view instead of moving it: the kernel refuses it for VM_PFNMAP and VM_DONTEXPAND
  mappings, which TTM (amdgpu) mappings are (EINVAL). It works on memfd (`--probe` shows it), so it would not carry over.
- A batched mprotect or munmap syscall does not exist; `process_madvise` is the only vectored call, and it only zaps.
- dma-buf views (one mmap at any offset): an always-valid buffer cannot be exported, and exportable buffers put
  the blocks back into every submission's buffer list, which Kyty left for the reasons in `BlockSize`'s comment.

## ammwin backend (`--backing ammwin` or `--strategy ammwin`)

Replays the trace through the prototype module in `../bc250-ammwin` (`ammwin.h` is its uapi; build.sh checks the
copy in ammbench.c against it). It is a backing and a strategy at once: the other strategies make views of a memfd
or of GEM buffers and do not apply to it, so `--backing ammwin` with another `--strategy` is refused. It can be
named next to them, `--strategy baseline,ammwin` on a memfd or gem run, to compare them in the same rounds; `all`
does not include it.

- Setup: one open of `/dev/ammwin`, `AMMWIN_IOC_POOL_CREATE` of the pool ammbench computes anyway (whole 16 MiB
  blocks covering the `# pool` lines or `--pool-base`/`--pool-size`), and one `mmap(MAP_SHARED|MAP_FIXED_NOREPLACE)`
  of the window over the guest addresses plus 34 MiB for the tool (32 MiB scratch for checks, then one page per
  pool block). The window must fit the module's 32 GiB, the pool its 8 GiB.
- An `M` line is one MAP op (RW) at its `dmem` offset from the pool's first block, whatever block boundaries it
  crosses. A map over live pieces needs no separate unmap: the MAP replaces them. A `U` line is one UNMAP op over
  the part of its range that held live mappings (none if nothing was mapped there). With a map-only trace the
  synthesized unmaps are one UNMAP op per victim mapping, as the other strategies unmap whole victims.
- Batching: with `B` lines one `AMMWIN_IOC_BATCH` per command buffer (every op since the previous `B`, in trace
  order); without them one call per `--batch K` ops (default 1). A queue of more than 4096 ops is cut into calls
  (`aw_forced_flushes`); ops after the last `B` go out at the end of the replay, inside the measured time.
- `--ammwin-flush zap|ipi-op|ipi-batch|none`: the module's flush mode (see `ammwin.h`). Default `ipi-batch` where
  the module reports `AMMWIN_CAP_IPI_FLUSH`, otherwise `zap`; stderr and `aw_flush_mode`/`aw_flush_default` say
  which. The IPI modes are refused on CPUs with PCID. `none` needs `insmod ammwin.ko unsafe_noflush=1`.
- A pool block gets its pages (16 MiB, zeroed) at first use; as with GEM blocks this happens outside the timed calls
  (one page of the block is mapped in the tool's area and stays mapped, so it costs no flush; `bo_created`,
  `bo_create_ms`).
- Timing: `flush_us_*` is one BATCH call; `map_us_*` and `unmap_us_*` are each op's equal share of its call (with
  `--batch 1` the op's own time); `sys_us_per_map` is all call time divided by the maps, as for the others.
- Touch (`--touch`, `--toucher`): a mapping is touched after the call that installed it, and not at all if a later
  op of the same call took it away again. With batches of several ops this is the difference to the other
  strategies, which touch each view right after its own map.
- Verify: `/proc/self/maps` shows one VMA, and `/proc/self/pagemap` does not look into a VM_PFNMAP VMA, so the
  check is different: the window must be one VMA; every guest page the model has nothing live at must fault when
  read (`aw_verify_probes`; about 2 us per page, so some seconds for a 25 GiB window, `aw_verify_ms`; `--no-verify`
  skips it); and every page of every live mapping must be the pool page the model says (a tag written through the
  guest address is read back through a read-only view of the pool range in the scratch area). With
  `--ammwin-flush none` a readable unmapped page is counted (`aw_verify_stale`) instead of failing the check.
- Not possible: `--gpu-va`, `--gpu-va-wait`, `--prealloc`, `--view-map`, `--probe`. A piece has no buffer object
  that a GPU VM could bind; the GPU half belongs to a later amdgpu stage of this work.
- `--ammwin-mock` emulates the ioctl with mmap calls on a memfd. It exists to test this tool's bookkeeping where the
  module is not loaded; its times say nothing about the module.

Fields: `aw_batches` (calls), `aw_ops`, `aw_ops_per_batch`, `aw_flushes` and `aw_flush_cpus` (summed from the
module's answers: zap calls or IPI rounds, CPUs addressed), `aw_pages_installed|cleared|replaced`, `aw_caps`,
`aw_flush_ceiling`. The module's IPI rounds are function-call interrupts and do not show in `TLB:`; compare by
`cal_*` (the kernel's own shootdowns arrive as function calls too, so `cal_*` counts both kinds).

`--selftest` runs the aliasing and final-state checks of the other strategies for ammwin as well, plus a batch case
(three MAPs and an UNMAP in one call, a MAP over the middle of a live piece, an UNMAP over parts of two pieces):
always against `--ammwin-mock`, and against `/dev/ammwin` in zap and, where offered, both IPI modes when the module
is loaded. Without the module that part prints `result=SKIP` and does not fail.

## winmap backend (`--backing winmap`)

The ammwin strategy (its queue, batching, touch and verify as above) with the kernel's
`DRM_IOCTL_AMDGPU_BC250_WINMAP` as the device instead of `/dev/ammwin`: linux-cachyos-bc250 patch 0044, BC-250
kernels only. The uapi is copied into ammbench.c; `UAPI_INC=<headers_install>/include ./build.sh` checks the copy
against the patched kernel's header.

- Setup: open of `--device` (default `/dev/dri/renderD128`, must be amdgpu), QUERY (version 1, switched on by
  `amdgpu.bc250_winmap`), with the GPU side the fd's VM set up as `--gpu-va` does (timeline syncobj, explicit
  sync, PRT net over the guest window), then CREATE of one window over the guest addresses plus 34 MiB for the tool
  and one `mmap(MAP_SHARED|MAP_FIXED_NOREPLACE)` of it. The window must fit the kernel's 64 GiB; the whole pool
  stays pinned and must fit `amdgpu.bc250_winmap_pin_mib` (default 12288).
- The pool is GEM buffers made as Kyty makes them and as `--backing gem` does (16 MiB, GTT, 2 MiB alignment,
  `VM_ALWAYS_VALID`, pages allocated through a DRM mmap; `--prealloc` makes them all up front). At a block's first
  use one page of its buffer is mapped in the tool's area and stays mapped: the window pins a buffer while a CPU
  piece maps it and unpins it after the last one, and this keeps pin and unpin out of the timed calls
  (`bo_created`, `bo_create_ms`). Kyty could do the same; a run without it is not offered.
- An op maps one buffer, so an `M` line that crosses a block boundary is cut there: one queued op and one kernel op
  per block (`aw_ops` counts these). UNMAPs are as for ammwin.
- Batching: one BATCH per `B` line (every op since the previous `B`), else per `--batch K` ops; at most the kernel's
  `max_ops` (4096) per call, more is cut (`aw_forced_flushes`).
- GPU side (default): every op of the guest window also maps (`READABLE|WRITEABLE|EXECUTABLE`, as Kyty's BindView)
  or unmaps (back to PRT where explicit sync is taken, else cleared, as its UnbindView) the range in the fd's GPU VM,
  inside the same call, with `AMDGPU_VM_EXPLICIT_SYNC` and the timeline syncobj as `--gpu-va` uses them. Compare
  with `--backing gem --gpu-va`. `--gpu-va-wait` waits for each call's page-table update inside its time (gem:
  each GEM_VA's). The end-of-run wait is `gpu_drain_ms`, as for gem.
- `--winmap-skip-gpu`: CPU side only (`SKIP_GPU`); compare with `--backing gem` without `--gpu-va`.
- The tool's own ops past the guest window (first use of a block, verify's scratch views) are CPU only.
- Fields: as ammwin, plus `wm_gpu`, `wm_max_ops`, `wm_max_pinned_mib`, `wm_eintr` (calls repeated after EINTR: an
  op sets the state of its whole range, so the same batch again ends in the same state). `backing=winmap` or
  `winmap-skip-gpu`, `gpu_va=1` with the GPU side. The kernel does not report flush counts (`aw_flushes` stays 0;
  one CPU TLB flush per call, see `tlb_*` and `cal_*`); `aw_pages_cleared` includes replaced PTEs.
- Not possible: `--ammwin-flush`, `--ammwin-mock`, `--view-map`, `--probe`.

`--selftest` runs the ammwin checks against the window map twice, with the GPU side and with `--winmap-skip-gpu`,
when `--device` is an amdgpu node whose kernel has the ioctl switched on. Otherwise it prints `result=SKIP` with
the reason (no node, no permission, not amdgpu, no such ioctl, `amdgpu.bc250_winmap=0`) and does not fail; a
wrong version or an unexpected QUERY error is a FAIL.

## Load

`--threads N` spinners (default 15, at most online CPUs minus one when pinned), each pinned to its own CPU; the
mapper has the last CPU. A spinner walks 64 private pages and reads one byte from a recently mapped guest view per
iteration, so TLB shootdowns reach it and cost it refills. `--touch none|first|all` touches each new view,
`--toucher spinner` (default) from one of the spinners, as the game's own threads do, `--toucher mapper` from the
mapping thread (then the touch time is measured there). `--touch-op read` leaves the pages clean. With
`--touch none` views have no PTEs and unmaps flush nothing: use it only to see bare syscall cost.

Spinner throughput is counted outside the touch jobs and compared with a calibration second in which the mapper
computes without mapping anything (`spin_rel`; `--calib-ms`).

## Output

One `RESULT key=value ...` line per replay; with several strategies or `--runs N` a table of medians follows
(each replay runs in its own process, strategies in rounds). Main fields:

- `map_us_*`, `unmap_us_*`, `flush_us_*`: time inside the mapping syscalls of one map / unmap / batch flush
  (`view_us_mean`, `bind_us_mean`, `unbind_us_mean`: the CPU and GPU parts). Bookkeeping is never timed.
- `sys_us_per_map`: all of the mapper's syscall time divided by the number of maps. The figure to compare.
- `sc_*`, `sc_per_map`: syscalls by kind.
- `tlb_shootdowns`, `tlb_per_s`, `tlb_per_map`: delta of the `TLB:` line of `/proc/interrupts`, all CPUs, the
  whole machine (`tlb_background_per_s` is the rate during calibration). One flush counts once per CPU it reaches.
- `cal_ipis`, `cal_per_s`, `cal_per_map`, `cal_background_per_s`: the same for the `CAL:` line (function-call
  interrupts). A kernel shootdown counts in both lines, a flush round of the ammwin module only here.
- `minflt`, `minflt_mapper`: page faults of the process and of the mapper thread; `touch_us_mean`.
- `spin_rel`, `spin_faults` (reads of a view the mapper had just unmapped, caught and counted).
- `peak_mapped_mib`, `vma_at_peak_mapped`, `vma_peak` (sampled 8 times per run; `--vma-sample N`).
- `pace`, `speed`, `trace_span_s`, `trace_batches`, `pace_late`, `pace_lag_max_ms`, `pool_base`, `pool_mib`,
  `pool_from_trace`.
- `unmaps_from_trace`, `trace_unmap_lines`, `unmap_nothing`, `splits`, `implicit_unmaps`, `trace_aliases`; the
  `revive_*` fields.
- `stale_read`, `verify`, and what was refused: `zap_refused`/`zap_errno`, `populate_fail`/`populate_errno`,
  `direct_refused`, `zap_call` (which call did the batch zap).

## Kernel requirements

| Feature | Needed by | Linux |
|---|---|---|
| `MAP_FIXED_NOREPLACE` | the window reservation | 4.17 |
| `process_madvise` | batch-zap | 5.10 (syscall); `MADV_DONTNEED` on the caller's own process 6.13; `PIDFD_SELF` 6.14 (older: `pidfd_open`, the tool falls back); one TLB flush for the whole vector 6.16. Without it the tool uses one `madvise` per range and says so (`zap_call=madvise`) |
| `MADV_POPULATE_WRITE` | populate with the kyty/prefix view-map | 5.14 |
| mremap of several VMAs in one call | view-move on GEM without piece-by-piece moves | 6.17 |
| `AMDGPU_VM_EXPLICIT_SYNC`, PRT REPLACE | `--gpu-va` as Kyty does it | linux-cachyos-bc250 (patch 0031); probed, falls back to CLEAR |
| GEM_VA timeline fields | `--gpu-va-wait` | 6.16; probed |
| `/dev/ammwin` (uapi 1), readable and writable by the user | `--backing ammwin` | out-of-tree module `../bc250-ammwin` |
| `DRM_IOCTL_AMDGPU_BC250_WINMAP` (version 1), `amdgpu.bc250_winmap=1` | `--backing winmap` | linux-cachyos-bc250 patches 0043 and 0044 (not in MastaG's tree) |

The version numbers for process_madvise and mremap are from memory of the kernel history, not checked against a
tree; `--probe` shows what the running kernel does.

## Results on the BC-250, and what is untested

The gem, ammwin and winmap backends have run on the BC-250 (amdgpu, linux-cachyos-bc250) with the PPSA38500 trace that
Kyty wrote with `KYTY_AMM_TRACE_FILE`. `sys_us_per_map`, 6 runs each:

| Run | us per map |
|---|---|
| `--backing gem` (CPU side only) | 73.05 |
| `--backing gem --gpu-va` (Kyty's path) | 147.06 |
| `--backing winmap --winmap-skip-gpu` (CPU side only) | 5.17 |
| `--backing winmap` with the GPU side, kernel window map v1 | 95.12 |
| `--backing winmap` with the GPU side, one-job kernel window map v2 | 16-35 |

With the `../bc250-ammwin` module loaded, `--strategy ammwin --ammwin-flush ipi-batch` measured 2.77 us per map
against 152.8 us for Kyty's path (gem `--gpu-va`) in the same model; the module's own self-test and benchmark are in
`../bc250-ammwin/results-20261211`. Only the PPSA38500 trace has been replayed.

No results are recorded here for `--gpu-va-wait`, `--prealloc`, the strategies other than baseline on the gem and
winmap backends, or EINTR handling of the window map. On a new kernel run `--probe` and `--selftest` first.

Memory: the gem backend needs up to 6.25 GiB of GTT memory (memfd: the same in shmem). The ammwin module needs the
pool in memory (6.1 GiB for the PPSA38500 trace) and refuses a block that would take MemAvailable below its
`min_avail_mib` (2048). The winmap backend pins the whole pool (6.1 GiB for the PPSA38500 trace), which must fit
`amdgpu.bc250_winmap_pin_mib`.
