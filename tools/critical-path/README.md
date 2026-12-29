# P0 critical-path trace, version 1

Launch with `KYTY_CRITICAL_PATH=1` and an existing absolute `KYTY_CRITICAL_PATH_DIR`. The process exclusively creates `critical-path.p0` with mode 0600. It reserves 512 MiB by default (configurable with `KYTY_CRITICAL_PATH_MIB=16..1024`) once and writes fixed binary records to the mapping. The header counts attempted records, including records dropped after it fills. The monitor warns at 80%, 95% and full capacity. Each record publishes its type last. Analyze the file after the process has exited. A missing commit marker, capacity overrun, invalid sample, or missing event reduces analytical coverage. An output setup failure leaves the diagnostic disabled.

`KYTY_CRITICAL_PATH_GPU_EVERY=1` samples every eligible main-gfx chunk. Use a larger stride for fewer GPU clock packets or `0` for CPU-only measurement. Sparse samples cannot classify gaps that may contain unsampled work. P0 GPU packets require the BC-250 PCI device 0x13fe, a 100 MHz counter reported by AMDGPU, and the asynchronous native label path. The legacy `KYTY_NATIVE_GPU_FLIP_TRACE=gpu` owns the same scratch slice. Leave legacy flip tracing and span dumping off for P0. Keep `KYTY_FRAME_TIMES` enabled in each comparison arm.

## Binary layout

The format uses little-endian 64-bit words. Each record is 64 bytes and includes a type word followed by seven payload words. Unused payload words are zero. The first record uses the magic `0x315041505954594b` in the type word, followed by version, capacity including header, attempted records, start monotonic ns, PID, GPU sample stride, and record size. Type zero is an uncommitted record. CPU times use `CLOCK_MONOTONIC` nanoseconds unless marked as thread CPU or GPU ticks.

| Type | Payload in wire order |
|---|---|
| 1 enqueue | Parent/root fragment ID, push before, guest queue, producing guest ID or zero, dwords, push after |
| 2 REWIND stop | Parent ID, continuation fragment ID, detector return, predecessor fragment ID, scan start |
| 3 REWIND seen | Parent ID, continuation fragment ID, last invalid lower bound, first seen-valid upper bound |
| 4 fragment | Parent ID, fragment ID, known ready time or zero, worker begins fragment, effective guest queue, earlier REWIND gate fragment ID or zero |
| 5 translation | Chunk ID, parent ID, fragment ID, translation start, PM4 return, guest queue, status |
| 6 append | Chunk ID or zero, physical ring-local piece ordinal, append time, ring, flags |
| 7 handoff | Ring, piece ordinal, begin, end, method, CS sequence or stream counter, CS retry count |
| 8 tracker | Chunk ID, tracker first observed reached, GPU begin ticks, GPU end ticks, ring, tracker sequence, scratch slot or zero |
| 9 calibration | Ioctl begin, ioctl end, device ticks, Hz, success |
| 10 flip | Presenter-side title flip timestamp |
| 11 thread identity | Guest ID, Linux TID, timestamp, 32 bytes of guest name in four words |
| 12 thread CPU | Guest ID, Linux TID, timestamp, cumulative thread CPU ns, clock sampling bracket width, active wait kind plus one or zero |
| 13 thread wait | Guest ID, CPU sample timestamp, wait kind, cumulative wall ns, cumulative thread CPU ns, wait attempts, known polls |
| 14 unobserved | Related ID or zero, timestamp, reason code, guest queue if applicable |
| 15 clock configuration | Timestamp, reported Hz, counter bits, PCI device ID |
| 16 preparation | Fragment ID, flatten and chunk planning start, end |
| 17 EOP flip | Chunk ID, tracker observation, callback dispatch timestamp, ring, tracker sequence |

Translation status is zero for failed/fallback translation, one for successful CPU-only measurement, or the one-based scratch slot plus one for a sampled translation. Append flags are first segment `1`, last segment `2`, and held segment `4`. Handoff method is failed/missing `0`, CS ioctl `1`, or stream publication `2`. CS times bracket the accepted attempt and its transparent EINTR/EAGAIN retries. The stream bracket surrounds the trampoline counter store and visibility fence. End-to-end tracker and GPU times can precede CS return.

The scratch slot and chunk ID identify a single lifetime. A slot stays reserved until its existing tail tracker point is reached and its end tick is visible. A retired slot with missing data is intentionally left unavailable. Counter calibration epochs are inferred offline. The analyzer rejects samples across resets, counter rate discontinuities, missing calibration brackets and causal violations. Unobserved codes are exhausted thread slots `1`, unavailable thread clock `2`, outstanding GPU slot `3`, full per-ring handoff list `4`, and CPU fallback `5`.

## Interpreting the results

`analyze.py --trace critical-path.p0 --frames frametimes.csv` emits JSON. Optional `--flips`, `--host` and `--log` accept the legacy `flips.csv`, `host-samples.jsonl` and `timestamped-log.jsonl`. Those can also be analyzed without P0. `--start`, `--end` and `--origin` select the elapsed range and monotonic origin. Standalone frame times keep their original first-flip-relative clock. For a fixed 10-second run-relative window use `--start 250 --end 260` or the scene markers for the new run.

The analyzer interpolates between two nearby measured ioctl brackets, allowing a ±5,000 ppm deviation from nominal frequency, rejecting successive rate discontinuities beyond 100 ppm after bracket uncertainty, and adding a conditional 100 ppm between-anchor drift allowance. This is a calibrated estimate, not proof of an invariant clock between anchors. The bound assumes the PM4 and ioctl count the same reference clock. The ioctl results and begin/end, publication and completion order checks test that assumption during execution. Anchors with brackets wider than 1 ms are dropped. Individual span edges must be within 3 s of the two neighboring anchors. Missing anchors, invalid order, missing GPU ticks, and clock failures are reported separately. Consecutive main-ring spans are compared in append order with a running end frontier. Observed overlap, classified gap intervals, candidate intervals with unknown work, and time outside all bounds have separate output fields.

Gap classifications are inferred from the next observed chunk and its CPU timeline. Before a proven top-level enqueue the bucket is title-not-ready. A continuation uses the worker's seen-valid stamp and the last observed invalid bound. The gap between those observations includes polling and scheduling and stays unclassified. Ready-to-translate, preparation and translation, publish, and postpublish refer to intervals along the recorded delivery path. Publish includes the time after translation while pieces wait for append or handoff. The handoff bracket itself stays unclassified. Postpublish can include kernel queueing, CP work, other scheduled work, and delay to the first marker. Held pieces can extend a span internally. Span union and the overlap column describe marker timing on the ring. They do not measure shader utilization or identify the release that satisfied any wait. CPU fallback, missing pieces, sparse samples, and discontinuities limit attribution. A fully classified candidate gap is still a temporal association, not proof of a title dependency.

Thread summaries use the emulator's guest thread ID across the lifetime of the thread and associate it with the Linux TID and recorded name. Each outer HLE wait scope charges wall and CPU time once, including any nested waits under the outer category. Snapshots sample a thread's total CPU clock and wait counters every two seconds, with a partial active-wait interval when available. Scope time includes HLE bookkeeping and time descheduled while in the scope. Known futex value-mismatch returns and nonblocking mutex/semaphore attempts are counted as polls. Time outside the probes can contain useful work, userspace polling, other HLE functions, or descheduling. APR and AMM completion waits are reported separately. The analyzer does not pair a hot thread's wait causally with a particular gfx gap. Host schedstat and PSI samples can add context on contention without profiling or changing scheduling.

The enabled recorder adds a background sampler, clocks and atomics in scoped waits, one pair of clock packets per sampled gfx chunk, and an AMDGPU timestamp ioctl at most once per second while eligible work is being translated. Default-off calls avoid recorder initialization and per-event locks or formatting. Actual frame-time overhead must be measured on the target scene.

## Real-frame latency proxies (`latency.py`)

With `KYTY_CRITICAL_PATH=1`, the recorder also logs successful guest pad
polls (`PadSample`), upscaler frame boundaries tied to their translated DCB
chunk (`FrameBoundary`), frame-generation GPU time per boundary (`FgGpu`),
presenter submits (`PresentSubmit`), dynamic-FG ticks (`DynamicTick`) and
every non-blank `vkQueuePresentKHR` (`Present`, with a synthetic flag:
generated frames are keyed by their newer real parent and never counted as
real frames).

    python3 latency.py /path/critical-path.p0 [--handle N] > frames.csv

Each row is one real frame that joins boundary → translation → guest
enqueue → present. These are timing proxies, not input-to-photon latency:
the poll is the newest guest pad read before the frame's enqueue (a temporal
association, not proof the frame consumed it), and the present time is when
`vkQueuePresentKHR` was called, not when the compositor or display showed
it. Use paired runs and compare distributions; an incomplete trace is
rejected.
