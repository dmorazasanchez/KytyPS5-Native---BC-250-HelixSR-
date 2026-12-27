// Kyty's switches the flag manager offers: those of the README's switch reference (checked against the
// source there), in tabs and sections. Each has the values it is offered with; "default" is what Kyty
// does without the switch. Frame generation (KYTY_FRAMEGEN, the Home menu's row) and the switches that take a path
// (MAKO FG's program and model, hang dump directory,
// write-watch file, black-box directory, grip dump directory, a frame-times file other than the default) are left to the
// env file.
//
// Texts name no game (gaps.md G43): a game's page shows them, and a row naming another game reads as that game's
// setting. A row or value that acts only on some titles carries a `needs` key that main.py's FLAG_TITLES maps to their
// title IDs; a game's page shows it only for those, the page for every game names them once ("Applies to"). Labels are
// plain values; the page marks the one that is the game's title default. Evidence (which game showed what) stays in
// ISSUES.md and default-candidates.md; tests/test_settings.py FlagTextTest checks both rules for every title.

// A value; with `needs`, offered only when get_flags' "supports" has that key true (a title gate, FLAG_TITLES).
export type Opt = [value: string, label: string, needs?: string];
export interface Flag {
  name: string;
  label: string;
  desc: string;
  def: string;
  opts: Opt[];
  // Shown only when get_flags' "supports" has this key true (the installed Kyty or its helper has the switch, and for
  // a title gate, FLAG_TITLES in main.py, the game is one it acts on).
  needs?: string;
  // Does nothing unless this other switch is on (1): greyed out until it is. One that has a value can still be changed.
  with?: string;
  // Does nothing on a screen without this (get_flags' "screen"): greyed out, with the reason. One that has a value can still be changed.
  screen?: keyof typeof SCREEN_NEEDS;
}
export const SCREEN_NEEDS = { vrr: "Needs a VRR screen" };
export interface Section {
  title: string;
  flags: Flag[];
}
export interface FlagTab {
  id: string;
  title: string;
  note?: string;
  sections: Section[];
}

const ONOFF: Opt[] = [
  ["1", "On"],
  ["0", "Off"],
];
const f = (name: string, label: string, def: string, desc: string, opts: Opt[] = ONOFF): Flag => ({ name, label, def, desc, opts });
const nums = (...v: string[]): Opt[] => v.map((x) => [x, x]);

export const FLAG_TABS: FlagTab[] = [
  {
    id: "cpu",
    title: "CPU",
    sections: [
      {
        title: "Threads",
        flags: [
          f("KYTY_THREAD_LAYOUT", "CPU layout", "PS5 layout", "Kyty's own threads on CPUs 13-15 and each game thread on its PS5 mask, as on a PS5", [
            ["1", "PS5 layout"],
            ["host", "Game on 0-12, host places"],
            ["0", "Host places all"],
          ]),
          f("KYTY_THREAD_RT", "Real-time priorities", "Off", "Game threads at real-time priority. Risk: a game froze with it in 1 of 3 runs"),
        ],
      },
      {
        title: "Synchronisation",
        flags: [
          f("KYTY_SYNC_FASTPATH", "Lockless sync fast path", "Off", "Event flag waits and semaphores skip the lock while no thread is queued"),
          f("KYTY_EQUEUE_WAKE_ALL", "Wake every event-queue waiter", "Off", "Adding or triggering an event wakes all threads waiting on the queue"),
          f("KYTY_EVENT_FLAG_WAKE_UNLOCKED", "Wake event-flag waiters after unlock", "Off", "Waiters an event-flag Set releases are woken after the flag's lock is left, not under it, so other threads wait less for that lock. A line in ~/.config/KytyPS5-Native/live also changes it while a game runs. Not measured in a game"),
          f("KYTY_GUEST_MUTEX_FAST", "Fast game mutexes", "Off", "A contended game mutex spins before sleeping and waiters are not handed the mutex in strict order until they have waited the starvation limit. Off: every unlock hands it to the first waiter, as before. The open-world title streams harder with it and overflowed its streaming buffer at load"),
          f("KYTY_GUEST_MUTEX_SPIN", "Mutex spin tries", "256", "How often a contended game mutex is tried before the thread sleeps; 0 sleeps at once", nums("0", "64", "1024")),
          f("KYTY_GUEST_MUTEX_STARVE_US", "Mutex starvation limit (us)", "1000", "A thread that has waited this long for a game mutex gets it handed over at the next unlock", nums("250", "4000")),
        ],
      },
      {
        title: "System calls",
        flags: [
          f("KYTY_POSIX_SETCANCELTYPE", "pthread_setcanceltype", "Off", "Provides the call to games that import it; threads stay deferred"),
          f("KYTY_LIBC_GUEST_GETENV", "Game-only getenv/setenv", "Off", "The game's getenv and setenv see an environment of their own, not the host's"),
          f("KYTY_REACHABILITY_DIR_SLASH", "Directory path ending in /", "Off", "CheckReachability reports such a path as not found. Not checked against a PS5"),
          f("KYTY_MEM_TRANSIENT_RETRY", "Retry faults during remaps", "Off", "A fault while memory is being replaced waits and retries instead of crashing"),
        ],
      },
    ],
  },
  {
    id: "gpu",
    title: "GPU",
    sections: [
      {
        title: "Shaders and registers",
        flags: [
          f("KYTY_NATIVE_GPU_GS_CUS_PER_SH", "Geometry waves: CUs per shader array", "Off", "Geometry (NGG) waves start only on the first N CUs of each shader array; pixel, hull and compute waves keep every CU. For the BC-250 stall with heavily instanced draws at more than 24 CUs; 6 is the factory 24 CUs' share. Frame-time cost not measured", nums("4", "6", "8", "10", "12")),
          f("KYTY_NATIVE_GPU_PS5_REGS", "PS5 register settings", "hqd,kfd_gds,shmem,align", "Register settings applied in native mode. align is the PS5's DWORD alignment mode; without it a buffer atomic at an unaligned offset halts the GPU", [
            ["hqd,kfd_gds,shmem,align", "Standard"],
            ["hqd,kfd_gds,shmem", "Without align"],
          ]),
          f("KYTY_NATIVE_GPU_ATOMIC_ALIGN", "Align buffer atomics", "Off", "Atomics at unaligned offsets get an aligned offset; the fallback for align", [
            ["1", "In place"],
            ["2", "Through stubs"],
            ["0", "Off"],
          ]),
          f("KYTY_NATIVE_GPU_POPS_SLEEP", "Pixel-ordering wait sleep", "64", "The sleep in ordered pixel shader wait loops that have none of their own. Without it waiting waves can starve the ones they wait for and hang the GPU; 0 leaves the loops as the game wrote them", nums("0", "16", "64", "256")),
        ],
      },
      {
        title: "Memory mapping",
        flags: [
          {
            ...f("KYTY_AMM_WINMAP", "Batched memory mapping (BC-250 kernel)", "On", "The game's streamed memory (AMM) is mapped in batches through the BC-250 kernel's window map: one CPU and one GPU page-table update per mapping call instead of one per piece. Needs the BC-250 window-map kernel (linux-cachyos-bc250 patches 0043/0044); does nothing on other kernels. Measured on one title only", [
              ["1", "On"],
              ["0", "Off"],
              ["2", "GPU side only"],
            ]),
            needs: "amm_winmap",
          },
          {
            ...f("KYTY_AMM_WINMAP_BATCH", "Batch window operations", "On", "With batched memory mapping on, window operations wait until the batching scope ends and go to the kernel together; Off sends one batch per mapping call. For diagnosis", [
              ["0", "Off"],
            ]),
            needs: "amm_winmap",
          },
          {
            ...f("KYTY_DMEM_WINMAP", "Batched mapping of other direct memory (BC-250 kernel)", "Off", "Direct memory below the streamed-memory range is mapped in batches through the BC-250 kernel's window map: windows over the ranges in the next row (set at start) and over the game's PRT apertures (sparse memory, set when the game declares them). Shares the kernel's 16 windows with the row above; what does not fit maps as before. The CPU side opens only where the range is still empty. Needs the BC-250 window-map kernel; does nothing on other kernels", [
              ["1", "On"],
              ["0", "Off"],
              ["2", "GPU side only"],
            ]),
            needs: "dmem_winmap",
          },
          {
            ...f("KYTY_DMEM_WINMAP_RANGES", "Window ranges for the row above", "None", "Guest ranges that get windows at start when the row above is on, from a trace of where the game maps its loading data. Offered for the games a range was traced for. Used only with the row above on", [
              ["0x1000000000+192G", "0x1000000000 +192 GiB", "dmem_range_1000000000"],
              ["0x8000000000+256G", "0x8000000000 +256 GiB", "dmem_range_8000000000"],
              ["0x2000000000+16G", "0x2000000000 +16 GiB", "dmem_range_2000000000_one"],
              ["0x2000000000+16G,0x3000000000+16G,0x4000000000+16G,0x5000000000+16G", "Four of 16 GiB from 0x2000000000", "dmem_range_2000000000"],
            ]),
            needs: "dmem_winmap",
          },
          f("KYTY_NATIVE_GPU_VA_DEFER", "Deferred page-table updates", "On", "Mapping calls return before page tables are updated. Off: the waits stay inside the mapping calls, for a game that stutters with it on"),
          f("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP", "Flush compute VMIDs on map", "Off", "After a mapping change, also invalidate compute queues, so queued compute work sees memory mapped after it was queued. Costs frame time", [
            ["1", "While compute work queued"],
            ["2", "Always"],
            ["0", "Off"],
          ]),
          f("KYTY_NATIVE_GPU_RELEASE_ACKED", "Release acknowledged buffers", "Off", "Retired buffers are released without a new flush"),
          f("KYTY_NATIVE_GPU_HANDLES_CACHE", "Cache the handle list", "Off", "Reuses the last resident-handle list while nothing changed"),
        ],
      },
      {
        title: "Command stream",
        flags: [
          f("KYTY_NATIVE_PATH", "Run command buffers as written", "On", "The game's command buffers run on the GPU from the game's own memory; only the packets Kyty must change go through the translator (superkeka's native path). Turns on all of its parts. Tried on nine games; a game that hangs or stalls with it on runs with it off"),
          f("KYTY_NATIVE_GPU_TYPED_BASES", "Keep indirect draw bases", "On", "Indirect draws keep the game's bases; off gives superkeka's form"),
          f("KYTY_NATIVE_GPU_TYPED_BASE_ELISION", "Leave out repeated draw bases", "Off", "A base the GPU provably holds already is not set again. Acts only with \"Keep indirect draw bases\" on. Not measured"),
          f("KYTY_NATIVE_GPU_PACK_RESTORE", "Pack restored registers", "Off", "Adjacent restored registers go out in one packet: same values, fewer dwords. Not measured"),
          f("KYTY_NATIVE_GPU_TRANSLATE_FAST", "Faster command translation", "On", "The translator keeps its register copies between calls instead of copying them each time: same output, about 4-10% less translation time in MastaG's bench. Not measured in a game here"),
          f("KYTY_NATIVE_GPU_TRANSLATE_SPLIT", "Translation helper thread", "Off", "A helper thread does the translator's memory-reference work alongside it: same output, about 5-8% less with the faster translation. Slower when the translating thread has under two CPUs of its own (two threads of one core included). Not measured in a game here"),
          f("KYTY_NATIVE_GPU_REGISTER_ONCE", "Copy unpatched register runs at once", "Off", "Register packets that none of the active patches can change skip the per-register walk and are copied in runs: same output (dmorazasanchez's; on by default in his build). Not measured in a game here"),
          f("KYTY_NATIVE_GPU_FLATTEN_BOUND", "Free the idle flatten buffer", "Off", "Frees the kept command-flattening buffer (over 4 MiB) after 1024 command buffers in a row used under a quarter of it. The next large one grows it again. From a code review, not a title seen growing it"),
          f("KYTY_NATIVE_GPU_LABEL_AHEAD", "Run labels as written", "Off", "Labels a wait depends on run in the order written. Risk: the mechanism of an earlier freeze"),
          f("KYTY_NATIVE_GPU_COND_WAITS_NATIVE", "Keep conditional waits on the GPU", "Off", "A game's wait inside a conditional block stays on the GPU instead of cutting the command buffer there, which drops the block with the rest of the buffer (Cralant's PR 42; on by default in his build). Not measured here"),
          f("KYTY_NATIVE_GPU_TESS_FLUSH", "Flush before the tessellation rings", "Off", "Native mode: Kyty sends the two flush events (VS_PARTIAL_FLUSH, VGT_FLUSH) before it rewrites the tessellation ring registers at the start of each graphics job, as Mesa's drivers do (huntyh's PR 74; on by default in his build). Only acts once a game has set tessellation rings. Its cost at every job start is not measured here; a candidate for rare graphics stalls, not proven"),
          f("KYTY_NATIVE_GPU_CHAIN_WAIT_MS", "Wait for commands still being written", "Off", "Native mode: a game may hand over its commands while other threads of it still write what they jump to; Kyty then waits for them before it reads on. Try it when parts of the picture flash. The value is the longest wait for one jump; a game that never finishes one stands still that long. Not measured on many games", [
            ["0", "Off"],
            ["2000", "Up to 2 seconds"],
          ]),
          f("KYTY_NATIVE_GPU_STREAM_SLICE", "Slice open streams", "Off", "Long graphics streams are cut at chunk boundaries"),
          f("KYTY_NATIVE_GPU_STREAM_SLICE_DW", "Slice size (dwords)", "20480", "Bound of one slice; acts only with \"Slice open streams\" on; 0 removes this bound", nums("10240", "40960", "0")),
          f("KYTY_NATIVE_GPU_STREAM_SLICE_WORK", "Slice work items", "240", "Draws and dispatches in one slice; acts only with \"Slice open streams\" on; 0 removes this bound", nums("120", "480", "0")),
          f("KYTY_NATIVE_GPU_STREAM_SLICE_MS", "Slice time (ms)", "4", "Time one slice may span; acts only with \"Slice open streams\" on; 0 removes this bound", nums("2", "8", "0")),
          {
            ...f("KYTY_NATIVE_GPU_STREAM_GUARDS", "Stream guards", "Off", "A stream trampoline the GPU still uses when its wait times out ends the GPU path instead of being overwritten (which has hung the graphics ring), and stream restarts happen only while the CP shadow restores the CP state. From David's fork"),
            needs: "stream_guards",
          },
          f("KYTY_NATIVE_GPU_REWIND_RELEASE", "End stream before rewind waits", "Off", "Ends the open stream before inlining sleeps on a rewind wait"),
          f("KYTY_NATIVE_GPU_PICK_CURSOR", "Rotating slot cursor", "Off", "Submission slots are searched from a rotating start"),
          f("KYTY_NATIVE_GPU_SPIN_PACER", "GPU spin pacer", "Keep", "Leaves out a game's GPU frame-pacer dispatch", [
            ["skip", "Skip"],
            ["keep", "Keep"],
          ]),
          f("KYTY_NATIVE_GPU_CTX_PRIORITY", "Submission priority", "Normal", "GPU scheduler priority of the game's submissions", [
            ["low", "Low"],
            ["very_low", "Very low"],
            ["normal", "Normal"],
          ]),
          f("KYTY_AGC_EVENT_DATA_PACKED", "Packed interrupt event data", "Off", "Interrupt event data carries the context id in its upper half"),
          f("KYTY_GPU_DRAIN_IN_SUBMIT_WAIT", "Work while waiting for a flip slot", "Off", "The GPU thread runs queued host commands while it waits"),
          f("KYTY_NATIVE_GPU_ACB_CUS_PER_SH", "Async compute CU cap", "Off", "Experiment: the game's asynchronous compute runs on at most this many CUs of each shader array, graphics keeps all; 6 is a factory 24-CU BC-250's share. For an async compute question, not a setting", nums("4", "6", "8")),
          {
            ...f("KYTY_NATIVE_GPU_STOP_SKIP_KFD", "Compute queue teardown at stop", "Skip after a stall", "When a game stops, Kyty destroys its compute queues; after a GPU stall that is left to process exit, because a teardown then frees a queue twice and takes the kernel down. Always skip / Never skip override that", [
              ["1", "Always skip"],
              ["0", "Never skip"],
            ]),
            needs: "stop_skip_kfd",
          },
        ],
      },
      {
        title: "HDR calibration",
        flags: [
          f("KYTY_HDR_PEAK_NITS", "Display peak brightness (nits)", "981", "What a game is told when it asks for the console's HDR adjustment: the brightest small highlight your display shows. Games that ask fit their HDR picture to it; a value above what the display can do loses detail in highlights. Read at game start. Not used in SDR. Not tried in games yet", nums("400", "500", "600", "700", "800", "981", "1000", "1200", "1500", "2000", "4000")),
          f("KYTY_HDR_FRAME_NITS", "Display full-screen brightness (nits)", "637", "The brightest level your display holds over the whole screen; never above the peak (a higher value is not used, and the peak is answered instead when the peak is lower than this default)", nums("200", "300", "400", "500", "637", "800", "1000")),
          f("KYTY_HDR_MIN_NITS", "Display darkest level (nits)", "0.125", "The darkest level above black your display shows; 0 for an OLED", nums("0", "0.005", "0.05", "0.125", "0.3")),
          f("KYTY_HDR_METADATA", "Send the HDR calibration to the display", "Off", "With HDR output, the picture carries the calibration (peak, minimum, frame average) as HDR metadata, which gamescope passes to the display in place of its own default. gamescope does not change the picture with it; whether the display does is up to the display. Not measured on a display yet"),
        ],
      },
      {
        title: "Presentation",
        flags: [
          f("KYTY_FLIP_AHEAD", "Flip ahead", "Off", "A flip's copy is queued right behind its frame. Effect not measured"),
          {
            ...f("KYTY_VBLANK_FOLLOW", "Vblank follows the screen", "On", "No frame is repeated or dropped every 16 seconds on a TV of 59.94 Hz. Without VRR, the game's vblanks keep step with the screen's, as on the console; Off: a timer of Kyty's own, 60.00 a second", [
              ["0", "Off"],
            ]),
            needs: "vblank_follow",
          },
          f("KYTY_VBLANK_LEAD_MS", "Vblank lead (ms)", "6", "Fewer frames reach the screen a moment late, so motion is more even. Without VRR, the game's vblank comes this many ms ahead of the screen's own; 0: at no fixed distance, as with Vblank follows the screen off", nums("0", "2", "4", "9", "12")),
          {
            ...f("KYTY_DISPLAY_PACE", "Pictures timed by the screen", "On", "Frames don't wait in line behind Steam's frame limit, and with frame generation at 2x a 90 or 144 Hz screen without VRR gets its pictures at its own refreshes, up to 120 a second. Off: Steam's limit is not looked at, and those screens get 60 a second at most", [
              ["0", "Off"],
            ]),
            needs: "display_pace",
          },
          f("KYTY_VBLANK_HIGH_RATE", "120 Hz for every game", "Only games that ask", "Games without a 120 Hz mode can reach 120 fps too, but some then run at twice their speed. Only with Screen refresh rate set to 120 Hz by hand, not on Screen; by default only a game that asks for the PS5's 120 Hz mode gets 120, the rest 60", [
            ["always", "Every game"],
          ]),
          f("KYTY_NATIVE_GPU_EXPORT_EXPLICIT_SYNC", "Explicit sync on display buffers", "Off", "Buffers the presenter imports skip the kernel's implicit fences. Ignored with flip ahead; risk of a torn or stale image. Not measured"),
          f("KYTY_VO_KEEP_DCC", "Keep compression on re-registered buffers", "Off", "A video-out buffer registered again keeps its DCC state"),
          {
            ...f("KYTY_PRESENT_TILED_IMPORT", "Tiled import of display buffers", "On", "Native mode (on by default since 2026-12-17): the game's display buffer is carved into one VRAM buffer and shown as a tiled Vulkan image, one copy into the frame instead of a detile pass. Present passes 0.84 -> 0.36 ms a flip at 1080p and at 4K (2+2 and 1+1 runs); same picture. Smoke clean on 8 titles (2026-12-17). Under gamescope 3.17.0 frames came less even; not seen with 3.17.1. Buffers that are compressed (DCC) are left to the DCC import row", [
              ["0", "Off"],
            ]),
            needs: "present_tiled_import",
          },
          {
            ...f("KYTY_PRESENT_DCC_IMPORT", "DCC import of display buffers", "On, plain copies freed", "Native mode (on by default since 2026-12-17): a compressed (DCC) display buffer is shown straight from the game's buffer and its metadata, and the translator leaves out its copy into a plain buffer. Needs the BC-250 repository's Mesa (patches 0008/0009) with RADV_BC250_KYTY_DCC_IMPORT=1, which the launcher sets by default (=0 in the env file turns the driver side off); with another driver it does nothing and carves nothing. Buffers with 64-byte DCC blocks are read directly; other layouts are decompressed by the driver first (patch 0009). In the title measured: presenter 0.8 -> 0.15 ms a flip, picture identical to the copy, ~80 MiB given back by freeing the plain copies", [
              ["0", "Off"],
              ["1", "On, plain copies kept"],
              ["2", "Control: import, copy kept"],
            ]),
            needs: "present_dcc_import",
          },
          {
            ...f("KYTY_PRESENT_IMPORT_GTT", "Import carves in GTT", "Off", "Native mode: the display buffers carved for the tiled and DCC imports go into GTT (system RAM) instead of the 512 MiB VRAM carve-out, which stays free for what must live there. Costs RAM: a carved buffer is held twice (at 4K: 4 x 32 MiB). Test switch; present cost not yet compared with VRAM carves", [
              ["1", "On"],
            ]),
            needs: "present_import_gtt",
          },
          {
            ...f("KYTY_VRR_ANCHOR", "VRR: count vblanks from their due time", "Off", "On a VRR screen a 60 fps game runs at 60 fps and not at 59.8; hardly visible. The next vblank and flip are counted from when they were due, not from when Kyty's vblank thread woke (about 50 us late each time), (16.720 -> 16.667 ms a frame measured). Log only: the lateness every 600 vblanks, timing unchanged. No effect without VRR", [
              ["1", "On"],
              ["0", "Log only"],
            ]),
            needs: "vrr_anchor",
          },
          {
            ...f("KYTY_VRR_TELL_TITLE", "Tell the game about VRR", "Off", "On a VRR screen the game is told that VRR is in use, as on a console, and can choose its pacing for it: some games then offer a VRR option, or a higher frame rate in their 120 Hz mode. A game may also ask for a fixed rate then. Not measured yet"),
            needs: "vrr_tell",
            screen: "vrr",
          },
          f("KYTY_MENU_PAUSE", "Pause in menu", "On", "While the Home menu is open the game is told the system's menu covers it, as on a console. A game that checks this pauses itself and goes on when the menu closes; one that does not check keeps running. Online games usually keep running by design. The Home menu has the same choice (Settings, Console), where it takes effect at once; both change the same setting for every game, and a value on a game's own page wins for that game", [
            ["0", "Off"],
          ]),
          {
            ...f("KYTY_FALLBACK_TICK", "Notices while no menu is open", "On", "On by default: when an image option stops running as set (for example the upscaler stops by itself), the notice comes up within a quarter of a second, also while no menu or overlay is drawn. Own thread: the same, checked from a thread of its own so that nothing of it runs while a frame is shown (being measured). Off: it waits until a menu or overlay is next shown", [
              ["2", "Own thread"],
              ["0", "Off"],
            ]),
            needs: "fallback_tick",
          },
          {
            ...f("KYTY_FALLBACK_TICK_LOG", "Log the cost of the notice check", "Off", "Diagnostic. Off: the log gets a line only when one check took 2 ms or more. On: a line every 10 seconds with how many checks ran, their mean and longest time, and the longest time of each part (fallback check, notice, plan file)"),
            needs: "fallback_tick",
          },
        ],
      },
    ],
  },
  {
    id: "memory",
    title: "Memory",
    sections: [
      {
        title: "Streaming (AMPR)",
        flags: [
          f("KYTY_AMPR_CROSS_WAKE", "Wake across engines", "Off", "A waiting worker wakes when the other engine moves instead of polling"),
          f("KYTY_AMPR_OWNER_LOOKUP", "Resolve buffer owners", "Off", "Map commands are matched to the command buffer that owns the buffer"),
          f("KYTY_APR_DIRECT", "Direct reads", "Off", "Game data read with O_DIRECT, bypassing the page cache"),
          f("KYTY_APR_LOOKAHEAD", "Read look-ahead", "Also next submissions", "More game-data reads in flight at once, so slow storage overlaps them. 2 (the default for every title) cut a title's startup slow frames by about 20 % from a USB drive; neutral on the other titles checked", [
            ["1", "Past completion writes"],
            ["2", "Also next submissions"],
            ["3", "Also past met waits"],
            ["0", "Off"],
          ]),
          f("KYTY_APR_WORKERS", "Read threads", "8", "Threads that run game-data reads", nums("4", "12", "16")),
          {
            ...f("KYTY_ZAR_DONTNEED", "Drop .zar page cache", "Off", "For a .zar of 256 MiB or more, the kernel drops the file's page cache after every 64 MiB read, so the archive keeps less RAM beside the game; re-reads come from the disk again. Not measured on its own. From David's fork"),
            needs: "zar_dontneed",
          },
          f("KYTY_AMM_APR_ORDER", "Ordered map and read", "On", "Overlapping maps and reads wait for each other. Off for a game that reads a file into memory it maps afterwards: the two wait for each other and the screen stays black"),
        ],
      },
      {
        title: "GPU memory reclaim (AMM)",
        flags: [
          f("KYTY_AMM_RESIDENT_PACK", "Reclaim GTT", "Off", "Packs resident blocks to free GTT memory"),
          f("KYTY_AMM_DEMOTE", "Demote unused blocks", "Off", "Blocks not used lately are moved out of VRAM"),
          f("KYTY_AMM_VA_BATCH", "Batch address updates", "Off", "Address-space updates are sent in batches"),
          f("KYTY_AMM_FAST_RESERVE", "Indexed placement search", "Off", "Automatic memory placements are found through a per-block index instead of a full scan, with the same result; Compare runs both and logs the first difference. Acts only with \"Reclaim GTT\" on in this build. A line in ~/.config/KytyPS5-Native/live also changes it while a game runs", [
            ["0", "Off"],
            ["1", "On"],
            ["2", "Compare"],
          ]),
        ],
      },
      {
        title: "Host memory",
        flags: [
          f("KYTY_MALLOC_MMAP_THRESHOLD", "Allocator mmap threshold", "glibc's", "Fixes glibc's threshold, so less freed memory stays held (20-70 MiB instead of 433 MiB in the title measured)", nums("1M", "4M", "16M", "32M")),
          f("KYTY_DIRECT_MEMORY_SHRINK_MB", "Shrink game memory (MiB)", "0", "Tells the game this many MiB less direct memory than a PS5 gives, for a game that fills all of it, so an upscaler fits. The game may stream less detail. Applies at the next start", [
            ["0", "Off"],
            ["1024", "1024 MiB"],
            ["1536", "1536 MiB"],
            ["2048", "2048 MiB"],
            ["3072", "3072 MiB"],
          ]),
          {
            ...f("KYTYPS5_OOM_ADJ", "Out of memory: keep the game", "Off", "When RAM runs out, Linux's OOM killer ends one process. On: Kyty and what it starts get a lower oom_score_adj than the session's 200 (system services have 0), so another process is ended first; gamescope and its Xwayland (the screen the game runs on) get the same value and keep it after the game; HLX's helper stays first in line. Needs passwordless sudo for choom (the game's log says when it is refused). It does not add memory: a game that needs more than there is still runs out", [
              ["-500", "On (-500)"],
              ["-250", "Mild (-250)"],
              ["-900", "Strong (-900)"],
            ]),
            needs: "oom_adj",
          },
        ],
      },
      {
        title: "PlayGo",
        flags: [
          f("KYTY_PLAYGO_UNKNOWN_IDS", "Unknown chunks installed", "On", "Without a chunk list every chunk counts as installed"),
          f("KYTY_PLAYGO_HACK", "PlayGo hack", "Off", "The same as --playgo-hack"),
        ],
      },
    ],
  },
  {
    id: "av",
    title: "Audio & video",
    sections: [
      {
        title: "Audio",
        flags: [
          f("KYTY_AUDIO2_PUSH_WAIT_SLOT", "Audio queue as on the console", "Off", "The game's sound queue holds one block more, and a waiting push returns only once a block is free, as on the console. Up to 21 ms more sound delay in some games; no gain measured yet"),
          f("KYTY_ACM_ASYNC", "Audio codec on its own thread", "Off", "ACM batch jobs run on a thread of their own"),
          f("KYTY_SPEAKER_ANGLES", "Speaker directions as on the console", "On", "A game that asks where the speakers stand is told left and right, sides and backs as a console says them. Off: as Kyty said before, left and right the other way round, for a game whose sound seems mirrored"),
          f("KYTY_ACM_PANNER", "Mix the console's sound chip does", "On", "Some games hand part of their mix to the console's sound hardware: the echo of a room worked out by ray tracing, or a busy scene's effects. On: Kyty does that mix. Off: it is left out, as before, and the echo has the wrong colour or sounds are missing"),
          f("KYTY_AUDIO_SPATIAL", "Full 3D sound scene", "Off", "For surround output (more than two speakers) and games that send their sound as a 3D scene. On: all of the scene is used, so directions are sharper. Off: only its coarse part. The Neural:X choice needs 7.1 output: sounds from above are also mixed so that a receiver set to DTS Neural:X plays them on its height speakers (checked on one receiver, a Denon AVR-S760H); with any other receiver setting they play in front and back. With On, an output that has ceiling channels (7.1.4) gets the sounds from above on them. Not Dolby Atmos", [
            ["1", "On"],
            ["neuralx", "On, for a receiver in Neural:X mode"],
            ["0", "Off"],
          ]),
          f("KYTY_AUDIO_HEIGHTS", "Ceiling channels", "On", "When the system's sound output has ceiling channels (7.1.4), 12-channel sound from games goes to them. Off: 7.1 at most, as before"),
          f("KYTY_AUDIO_HEADPHONES", "Headphones", "Off", "Diagnostic: the game is told its sound plays on headphones, as on a console with a headset on the controller. A game with a headphone mix may switch to it; the sound still goes to the same output. For hearing whether a game's mix changes. The Home menu has the same choice (Settings, Console), where it takes effect at once in a game that keeps checking; both change the same setting for every game, and a value on a game's own page wins for that game"),
        ],
      },
      {
        title: "Video playback",
        flags: [
          f("KYTY_AVPLAYER_THREADS", "Decoder threads", "4", "Threads for in-game videos (at most 16). A 4K video can fall behind with too few (one 4K 60 fps video needed 16). More than the host's CPUs are lowered to that count", nums("1", "2", "4", "8", "12", "16")),
          f("KYTY_AVPLAYER_THREAD_PRIO", "Decoder priority", "Idle", "Decoder threads at the lowest weight or at the game's priority", [
            ["normal", "Normal"],
            ["idle", "Idle"],
          ]),
          f("KYTY_AVPLAYER_DROP", "Drop late frames", "On", "Late frames are dropped so the video stays on time"),
          f("KYTY_AVPLAYER_CONVERT", "Frame conversion", "Direct", "Frames go straight into the game's buffer, or through the old sws_scale path", [
            ["direct", "Direct"],
            ["sws", "sws_scale"],
          ]),
          f("KYTY_AVPLAYER_TRIM", "Trim memory after a video", "On", "Returns freed memory after a video stops; holds allocator locks 1-11 ms"),
          f("KYTY_AVPLAYER_STATS", "Video statistics", "On", "One statistics line per video in the log"),
          f("KYTY_AVPLAYER_LOOP_TIMESTAMPS", "Loop time stamps", "On", "Video time stamps keep counting when a video loops; Off starts them again at 0 (a game's looping menu video ran out of memory with Off)"),
        ],
      },
    ],
  },
  {
    id: "input",
    title: "Input",
    sections: [
      {
        title: "Controllers",
        flags: [
          f("KYTY_PAD_PLAYERS", "More than one controller", "Join", "Join: a second controller plays only after its PS button and Player 2, as on a PS5, so a game that counts players starts solo. All: every connected controller is a player", [
            ["join", "Join"],
            ["all", "All"],
          ]),
          f("KYTY_PAD_DEAD_ZONE", "Stick dead zone told to games", "13", "How far from its centre a stick counts as at rest, of 128. A game that asks the console leaves out this much of the stick's travel. 13, about a tenth, is what a console was seen to say; 30, almost a quarter, is what Kyty said before. Higher helps a stick that drifts", nums("5", "13", "20", "30")),
          f("KYTY_PAD_TRACKPADS", "Two trackpads", "Split", "A pad with two trackpads splits the touch pad left and right, or uses the left one for all", [
            ["split", "Split"],
            ["single", "Single"],
          ]),
          f("KYTY_DUALSENSE_BT_HAPTICS", "DualSense haptics over Bluetooth", "On", "Sends the HD-haptics stream to a Bluetooth DualSense"),
          {
            ...f("KYTY_PAD_GLYPHS", "Button prompts for the pad in use", "Follow the pad", "Prompts show Xbox, Steam Controller or Switch Pro buttons drawn from Steam's own glyphs, following player 1's pad (the default; a DualSense keeps the game's own) or fixed to one set (applies at game start). Off keeps the game's own. Shown only for a game Kyty has a recipe for (this game: version 01.002.001)", [
              ["ps", "DualSense"],
              ["xbox", "Xbox"],
              ["steam", "Steam Controller"],
              ["switch", "Switch Pro"],
              ["0", "Off"],
            ]),
            needs: "pad_glyphs",
          },
        ],
      },
      {
        title: "Steam Controller (2026) grips",
        flags: [
          f("KYTY_STEAM_GRIP_HAPTICS", "Haptics on the grips", "On", "The game's haptics play on the grips"),
          // No row for KYTY_STEAM_GRIP_GAIN: the controller profile's "Haptics strength" is the one control for the
          // grips' level (Controllers page); the variable is a calibration for testing. A line of it in an env file
          // is kept and works, unlisted.
          f("KYTY_STEAM_GRIP_IDLE_OFF", "Grip audio off when idle", "On", "Turns the grips' audio mode off once quiet, on at the next sound. Off: on for the whole session"),
          f("KYTY_STEAM_GRIP_SPEAKER", "Pad speaker on the grips", "Off", "The game's controller speaker sound plays on the grips instead of the main output. A controller profile can set it per kind"),
          f("KYTY_STEAM_GRIP_SPEAKER_GAIN", "Pad speaker level", "1.0", "Level of the speaker sound on the grips (0-4)", nums("0.5", "1.0", "1.5", "2.0", "3.0")),
          f("KYTY_STEAM_GRIP_SPEAKER_GAIN_PUCK", "Pad speaker level, wireless", "Pad speaker level", "Over the wireless receiver; its 4 kHz loses more of a voice", nums("0.5", "1.0", "1.5", "2.0", "3.0")),
          f("KYTY_STEAM_GRIP_SPEAKER_GAIN_USB", "Pad speaker level, cable", "Pad speaker level", "Over USB (8 kHz)", nums("0.5", "1.0", "1.5", "2.0", "3.0")),
          f("KYTY_STEAM_GRIP_SPEAKER_FILTER", "Speech filter", "On", "Shapes the speaker sound for the grips: high-pass, a shelf where they are loudest, light compression"),
          f("KYTY_STEAM_GRIP_SPEAKER_HP_HZ", "Speech filter high-pass (Hz)", "300", "Below it the grips make little sound (20-2000)", nums("200", "300", "500", "800")),
          f("KYTY_STEAM_GRIP_SPEAKER_SHELF_HZ", "Speech filter shelf from (Hz)", "1200", "The grips are loudest at 1.2-2.6 kHz (200-3500)", nums("800", "1200", "1800")),
          f("KYTY_STEAM_GRIP_SPEAKER_SHELF_DB", "Speech filter shelf (dB)", "12", "Boost above the shelf frequency (-12 to 24)", nums("0", "6", "12", "18")),
          f("KYTY_STEAM_GRIP_PUCK_MONO", "Mono over the receiver", "Off", "Over the wireless receiver, 8 kHz mono to both grips instead of 4 kHz stereo: keeps more of a voice; haptics mixed to mono. A controller profile can set it per kind"),
        ],
      },
    ],
  },
  {
    id: "net",
    title: "Network & saves",
    sections: [
      {
        title: "Network",
        flags: [
          f("KYTY_DATA_MOUNT", "Writable /data for the game", "Off", "Gives the game a writable /data folder of its own (_Data/<title id>, also as /SYSTEM_ROOT/data), for a game or patch that keeps data there; without it such a store shows a loading error"),
          f("KYTY_DEVLOG", "Log folder for the game", "Off", "Gives the game the folder /devlog/app that development consoles have, for a game that writes its own logs there or stops when it is missing. It is _DevLog/<title id>, emptied at every start, and takes at most 64 MiB in a run. Writing there costs disk time while the game loads"),
          f("KYTY_APP0_OVERLAY", "Replacement files beside the game", "On", "Files in a folder named <title id>.overlay beside the game's folder or archive are used in place of the game's own files of the same path, and files only there are added; the game itself stays unchanged. The log lists every file used. Off: the folder is ignored"),
          f("KYTY_NET_CONNECTED", "Network connected", "Off", "The game is told the console is on a network. Nothing it sends leaves the PC unless Internet access is on too. For a game that stops when it finds no connection. Off: it is told there is no network, and a connection it tries anyway is refused"),
          { ...f("KYTY_NET_INTERNET", "Internet access", "Off", "What the game sends goes out: its connections and web requests reach its real servers, which can include usage data. Needs Network connected. Online play does not work even so"), with: "KYTY_NET_CONNECTED" },
          f("KYTY_PSN", "PSN sign-in", "Off", "Simulated: the game is told a made-up account is signed in. It is not a connection to PSN: no account of yours is used, and servers do not accept it", [
            ["1", "Simulated"],
            ["0", "Off"],
          ]),
        ],
      },
      {
        title: "Console settings",
        flags: [
          f("KYTY_SAVE_DIALOG", "Show the console's save dialog", "On", "When a game asks the console to let you choose a save, to confirm overwriting or deleting one, or to say there is no space, it appears over the picture and waits for your answer. Off: nothing is shown and everything is declined, so no save is chosen, overwritten or deleted, and saving by hand does not work in games that use it"),
          f("KYTY_MSG_DIALOG", "Show the game's message boxes", "On", "A question or message the game hands to the console to show (Yes / No, OK / Cancel, a progress bar) appears over the picture and waits for your answer: Left / Right and Cross, Circle for the last button. Off: it is not shown and answered at once with the button the game put the focus on: the first, also where that is Yes to deleting something, or No where the game starts on No. Every text is in live.log either way"),
          f("KYTY_SYSPARAM_HOST", "Date and time settings from this system", "On", "The time zone, daylight saving, date format and 12 or 24-hour clock a game asks the console for are this system's (its time zone; the formats of its locale, from the session or locale.conf). Off: UTC+3 without daylight saving, day/month/year and 24-hour, wherever the system is. The clock itself follows this system either way"),
        ],
      },
    ],
  },
  {
    id: "upscaler",
    title: "Upscaler",
    sections: [
      {
        title: "Game's TAA",
        flags: [
          f("KYTY_UPSCALER_KEEP_TAA_HASHES", "Keep TAA for listed shaders", "Off", "Keeps the game's TAA briefly while a post shader named in the profile runs"),
          f("KYTY_UPSCALER_EFFECTS_FROM_TAA", "Effects from the game's TAA", "On", "The glow and other effects are made from the picture the game has smoothed, the upscaler gets the raw one. Off: the glow of small lights can flicker"),
          f("KYTY_UPSCALER_COMPOSITE_KEEP_TAA", "Keep TAA on the composite route", "Off", "Keeps the game's TAA every frame on the composite route"),
          {
            ...f("KYTY_LIVE_RENDER_SCALE", "Live render scale", "Off", "On: the Render resolution rows (Game / Scale / Fixed) of the Home menu and the game's page change the game's render resolution, in the Home menu while it runs (the game's own TAA only; up to 2560x1440, what its render memory plan takes at 4K). Version 01.002.001 only; other versions: no effect", [
              ["menu", "On"],
              ["0", "Off"],
            ]),
            needs: "live_render_scale",
          },
          {
            ...f("KYTY_LIVE_RENDER_SCALE_SYNC", "Live render scale at the frame check", "On", "With the live render scale on: the game's render loop takes a change right before it decides whether to start its next frame, so the game resets with that frame held back, as for its own settings. Off: a change waits for the next start"),
            needs: "live_render_scale_sync",
          },
          {
            ...f("KYTY_UPSCALER_EXACT_INPUTS", "TAA-route inputs", "On", "With HLX FSR 4, HLX DLSS or FSR 3.1.4 (Kyty) and a render preset: the upscaler gets the game's own reactive mask (moving leaves and particles without motion vectors), the camera's near/far planes and field of view from the game instead of fixed values, and on the SDR picture FSR 4 is told it is gamma-encoded (0x158). Frames whose inputs fail stricter checks keep the game's TAA. From David's fork. Off: the cleared mask and fixed camera values used before. No effect on a version of the game whose inputs Kyty does not know", [
              ["1", "On"],
              ["0", "Off"],
            ]),
            needs: "exact_inputs",
          },
        ],
      },
      {
        title: "PSSR (the PS5 Pro upscaler)",
        flags: [
          {
            ...f("KYTY_PSSR_BASE", "PSSR inputs without Pro mode", "Off", "Experimental, on the game versions Kyty knows this path for (another version: the log says so and the game runs as without this row): the game takes its PS5 Pro PSSR path while keeping its PS5 graphics settings, and its own PSSR inputs (colour, depth, motion vectors, jitter) go to the upscaler chosen in the Upscaler row (HLX FSR 4, HLX DLSS, FSR 3.1.4 (Kyty)). No Pro mode and no extra memory. The render size: where the game has its own dynamic resolution, that, within the bounds the Render resolution rows set; otherwise the preset or the Render resolution row. Needs that upscaler at start, and frame generation off, FSR 3 or MAKO FG with a Kyty variant. Otherwise the game runs as without this row (the log says why). From David's fork", [
              ["1", "On"],
              ["0", "Off"],
            ]),
            needs: "pssr_base",
          },
          {
            ...f("KYTY_PSSR_FG_LIVE_FOV", "PSSR route: FSR 3.1.4 FG camera from the game", "On", "On by default since 2026-12-18, acts only with the PSSR inputs row and FSR 3.1.4 frame generation: FSR 3.1.4 takes the vertical field of view from the game's own projection of each frame (when it matches the PSSR inputs) instead of a fixed placeholder. Near and far planes come from the PSSR inputs either way. Off: the fixed placeholder. From David's fork", [
              ["0", "Off"],
            ]),
            needs: "pssr_live_fov",
          },
          {
            ...f("KYTY_PSSR_LIVE", "PSSR: live render size", "On", "On by default since 2026-12-18, acts only with \"PSSR inputs without Pro mode\" (versions 01.002.001 and 01.003.001): the Render resolution rows change the render size while the game runs (720p to 1440p), through the same reset the game uses without PSSR; the upscaler restarts for the new size (a few seconds of a plain upscale). Off: the render size is set at start", [
              ["0", "Off"],
            ]),
            needs: "pssr_live",
          },
          {
            ...f("KYTY_PSSR_BASE_FREE", "PSSR: give back its unused memory", "On", "On by default since 2026-12-18, acts only with \"PSSR inputs without Pro mode\": the game reserves about 310 MiB for the PS5 Pro's PSSR library; Kyty's PSSR does not use it, so that memory goes back to the system (the log's [pssr-base] lines say how much). Off: the memory stays taken", [
              ["0", "Off"],
            ]),
            needs: "pssr_base_free",
          },
          {
            ...f("KYTYPS5_TRINITY", "PS5 Pro mode", "Off", "Experimental, set per game: the game starts as on a PS5 Pro (--trinity) if it supports it (the game's log says \"Trinity support=yes\"). Pro mode uses more memory (Kyty adds 1216 MiB to the game's) and GPU time, and no game has been checked in it on this machine yet. On the native GPU path the game's PSSR upscale is only written with the PSSR row below", [
              ["1", "On"],
              ["0", "Off"],
            ]),
            needs: "trinity",
          },
          {
            ...f("KYTY_NATIVE_PSSR", "PSSR on the native GPU", "Off", "In Pro mode the game hands its upscale to PSSR (the PS5 Pro's upscaler); without this row nothing writes PSSR's picture on the native GPU path. Log: one line per kind of PSSR call with its inputs. Spatial: also a bicubic upscale of the game's picture into PSSR's output. HLX (offered for a game Kyty has a PSSR recipe for): the game's own colour, depth, motion vectors and jitter go to the upscaler chosen in the Upscaler row (HLX FSR 4, HLX DLSS, FSR 3.1.4 (Kyty)); calls it cannot take get the spatial upscale. From David's fork", [
              ["probe", "Log"],
              ["linear", "Spatial"],
              ["hlx-hdr", "HLX", "pssr_hlx"],
            ]),
            needs: "native_pssr",
          },
          {
            ...f("KYTY_PSSR_CB_SIL", "PSSR: shadow edge repair", "Off", "Experimental, on the HLX PSSR route only (the PSSR row on HLX, or PSSR inputs without Pro mode), any upscaler: repairs pixels of the game's half-width (checkerboard) sun shadows that come out dark where a thin object's edge splits a pixel pair, which the upscaler turns into a permanent vertical zipper along shadowed edges. Only pixels next to a depth edge that are much darker than their neighbours on the same surface change. Not yet checked on this machine. From David's fork", [
              ["1", "On"],
              ["0", "Off"],
            ]),
            needs: "pssr_cb_sil",
          },
          {
            ...f("KYTY_PSSR_TONEMAP_BRIDGE", "PSSR: DLSS tone bridge", "Off", "Experimental, on the HLX PSSR route with HLX DLSS only (does nothing with HLX FSR 4 or FSR 3.1.4 (Kyty)): the game's HDR picture is compressed with its own exposure before DLSS, DLSS runs in SDR mode, and the compression is undone exactly afterwards. Against white speckles DLSS leaves on thin bright edges such as wires against the sky. A large exposure change (more than 6x) restarts DLSS's history. Not yet checked on this machine. From David's fork", [
              ["1", "On"],
              ["0", "Off"],
            ]),
            needs: "pssr_tonemap_bridge",
          },
        ],
      },
      {
        title: "Frame generation: when frames are shown",
        flags: [
          {
            ...f("KYTY_FRAMEGEN_PACE", "Pacing of 2x", "Midpoint", "Frame generation at 2x (FSR 3 and MAKO FG): when the real frame is shown after the generated one, so that both stay about as long on screen. Midpoint: with VRR midway between the generated frame and the next one's predicted time; without VRR each frame gets the screen refresh nearest to its time, the game is not held to half the refresh rate, and when the screen has no refresh for both the generated one is left out. Half interval: with VRR half a real-frame interval after the generated frame is done; without VRR as Midpoint. Off: with VRR the real frame waits for the next flip and stays on screen for one refresh only; without VRR it takes the next vblank and the game runs at half the refresh rate at most. Without VRR a real frame waits for half a real-frame interval and one vblank at most (with VRR and one refresh). Without frame generation, on a 120 Hz screen without VRR: a frame that has missed its vblank by a little is shown at the refresh in between; Off: at the next vblank. A title that streams its command buffers needs KYTY_NATIVE_GPU_STREAM_SLICE=1, or the generated frame arrives a frame late. Measured with VRR only", [
              ["0", "Off"],
              ["1", "Half interval"],
            ]),
            needs: "fg_pace",
          },
          {
            ...f("KYTY_FRAMEGEN_PACE_LEAD", "Real frame pacing lead", "On", "Pacing of 2x: the real frame is handed over early by how late it has been so far (up to 2 ms), so it reaches the screen at its time. With draw-ahead: even 9-12.5 ms refreshes 57.3 -> 61.7 %, total at 8.33 ms unchanged (n=3, one title, MAKO FG)", [
              ["0", "Off"],
            ]),
            needs: "fg_pace",
          },
          {
            ...f("KYTY_FRAMEGEN_DRAW_AHEAD", "Real frame drawn ahead", "On", "Pacing of 2x: the real frame's screen image is drawn right after the generated frame, so at its time it only has to be handed over. Without it the real frame can reach the screen late and get the shortest refresh. Refreshes at the shortest 8.33 ms 36.9 -> 28.4 %, fps 47.39 against 47.62 (n=3+3, one title, MAKO FG)", [
              ["0", "Off"],
            ]),
            needs: "fg_pace",
          },
          {
            ...f("KYTY_FRAMEGEN_DYNAMIC_CLOCK", "Dynamic cadence clock", "Smooth", "How the dynamic cadence of frame generation (FSR 3 and MAKO FG) decides what each refresh shows. Tick: a real frame counts from the whole refresh it arrived at; when the game runs a little under half the refresh rate, some frames arrive three refreshes apart and each of those repeats one refresh and later skips one. Smooth: a real frame counts from where inside the refresh it arrived, and each refresh shows the picture a fixed delay back, so motion advances evenly and the generated frame lands wherever between its two real frames that needs. Applies at the next start. Measured on one title, one run each: refreshes whose motion step was off by more than a quarter of a refresh went from 7.8% to 0.4%; Smooth generates about 41 frames a second instead of 28, the game's own frame rate was unchanged.", [
              ["smooth", "Smooth"],
              ["tick", "Tick"],
            ]),
          },
        ],
      },
      {
        title: "Frame generation: FSR 3",
        flags: [
          {
            ...f("KYTY_FRAMEGEN_FLOW_DIRECT", "Optical flow without its copy", "On", "FSR 3 frame generation (fixed 2x): optical flow reads the frame itself at its own half size instead of a half-size copy made every frame, one copy and its memory (8 MiB at 4K) less. The same picture by design (the same filter, without the copy's rounding). From David's fork. Off: the copy, as before. Not with the dynamic cadence"),
            needs: "fg_flow_direct",
          },
        ],
      },
      {
        // KYTY_FRAMEGEN=mako with KYTY_MAKO_FG_HOST=<mako-fg-host> in the env file turns it on (MAKO FG's own terms:
        // binary-only, non-commercial; the setting names "MAKO FG").
        title: "Frame generation: MAKO FG",
        flags: [
          {
            ...f("KYTY_MAKO_FG_MODE", "MAKO FG mode", "Balanced", "MAKO FG by Eugenio Segala (KYTY_FRAMEGEN=mako in the env file): how often it searches for motion, every pair of real frames (Quality) to every 4th (Extra performance); less costs less GPU time. Not measured in Kyty", [
              ["quality", "Quality"],
              ["balanced", "Balanced"],
              ["performance", "Performance"],
              ["extra-performance", "Extra performance"],
            ]),
            needs: "mako_fg",
          },
          {
            ...f("KYTY_MAKO_FG_GUIDE_LINES", "MAKO FG motion detail", "720 lines", "MAKO FG builds its motion field from the game's depth and motion vectors, reduced by a whole number to at most this many lines (default 720: a 1080p render gives 960x540). More lines: finer motion edges, more memory and GPU time. Measured at 1080 against 720 lines (1080p render, held-out frames during camera pans, n=3 each, one title): generated frames 0.1-0.3 dB closer to the real ones, about 0.3 fps slower, about 100 MiB more for the guides and 74 MB more for the motion field", [
              ["1080", "1080 lines"],
              ["1440", "1440 lines"],
            ]),
            needs: "mako_fg",
          },
          {
            ...f("KYTY_MAKO_FG_FLOW", "MAKO FG motion resolution (%)", "80, less above 1440 lines", "MAKO FG: the resolution its motion search runs at, as a share of the frame. Lower costs less GPU time and misses small motion. Not measured in Kyty", nums("50", "60", "70", "80", "100")),
            needs: "mako_fg",
          },
          {
            ...f("KYTY_MAKO_FG_VARIANT", "MAKO FG variant", "Kyty + FSR 3 optical flow", "Which MAKO FG runs (MAKO FG by Eugenio Segala). Kyty + FSR 3 optical flow (default): Kyty runs MAKO FG's frame blend itself from the model files, along motion measured between the two frames (AMD FidelityFX optical flow, the pass FSR 3 frame generation runs), which also follows what moves only in the picture, such as a vehicle's shadow. Kyty + game motion vectors: the same with the title's own motion vectors (shadows and dust ghost). Original MAKO FG program: MAKO FG's own program (mako-fg-host; the Setup tab's MAKO FG files, or KYTY_MAKO_FG_HOST), started as a separate program, 327-356 MB more memory. The Kyty variants need a title with a frame generation profile. Applies at the next start. Without this line the older KYTY_MAKO_FG_RUNTIME (kyty, host) and KYTY_MAKO_FG_MOTION (flow, game) still decide. One title, standing, 120 s, n=1 per arm: 32.40 real fps with optical flow against 32.33 with the game's motion vectors (31.62 with FSR 3 frame generation); a vehicle's shadow and rear wheel ghost far less (by eye, one drive).", [
              ["flow", "Kyty + FSR 3 optical flow"],
              ["game", "Kyty + game motion vectors"],
              ["program", "Original MAKO FG program"],
            ]),
            needs: "mako_fg",
          },
          {
            ...f("KYTY_MAKO_FG_HUD_MASK", "MAKO FG HUD mask", "On", "With the Kyty variants of MAKO FG: interpolates the title's HUD-less frames and puts the newest real frame's HUD back on top, so the HUD neither looks doubled nor leaves pieces in the moving scene (off: the HUD moves with the scene). Needs a title profile with a HUD-less frame. Not measured yet", [
              ["0", "Off"],
            ]),
            needs: "mako_fg",
          },
        ],
      },
      {
        title: "HLX helper",
        flags: [
          {
            ...f("KYTY_HLX_BACKEND", "HLX DLSS backend", "D3D12", "Vulkan: HLX DLSS through HelixSR's own Vulkan kernels instead of D3D12 on vkd3d-proton; HLX FSR 4 stays on D3D12. The next start builds those kernels once (about 25 minutes on a BC-250)", [
              ["vulkan", "Vulkan"],
            ]),
            needs: "hlx_vulkan",
          },
          {
            ...f("KYTY_UPSCALER_RR_COMPOSITE", "Upscale at the final composite", "Off", "With an upscaler picked and a lower Render resolution written at start, the upscaler works at the game's final composite and writes the output size. For a game whose TAA writes at its render size, where an upscaler at the TAA upscales nothing. Needs an upscaler profile that names the final composite"),
            needs: "rr_composite",
          },
          {
            ...f("KYTY_RENDER_SCALE_CINEMATIC", "Scale the Cinematic mode too", "Off", "Render resolution Scale below 100 also lowers the Cinematic mode's 4K by the same percentage (80 %: 3072x1728), not only the Performance mode's 1440. Applies at the next start"),
            needs: "cinematic_scale",
          },
          {
            ...f("KYTY_HLX_SKIP_GUARD", "Skip list: drop stale lines", "Off", "HLX FSR 4 leaves out a shader set for good once a game ended while that set was being built (HelixSR's HLX_FSR_skip.txt); a slower set then runs (10.4 instead of 5.0 ms a frame measured). On: at the game's start, lines written under another vkd3d-proton (d3d12core.dll) than the one in use are dropped, the file kept as a backup first; lines for the one in use stay"),
            needs: "hlx_skip_guard",
          },
          {
            ...f("KYTY_HLX_SKIP_RETRY", "Skip list: one more try", "Off", "HelixSR cannot tell a shader set that fails to build from a game stopped (from Steam, a time limit, out of memory) while it was building: either leaves the set out for good. On: at the game's start, a line for the vkd3d-proton in use seen for the first time is dropped (the file kept as a backup first) and noted; if HelixSR writes it again, it stays. A set that really fails is built, and fails, once more"),
            needs: "hlx_skip_retry",
          },
          f("KYTY_HLX_PREWARM", "Prewarm the helper", "On", "HLX's Vulkan route loads its upscaler before the first frame; Off loads it at the first frame", [
            ["0", "Off"],
          ]),
          f("KYTY_HLX_PRERECORD", "Prerecord the frame", "Off", "The helper records the frame's upscale commands while the GPU still renders up to the hand-off (dmorazasanchez's; on in his build). Not measured here"),
          f("KYTY_HLX_EARLY_START", "Start at the boundary", "Off", "The prepared job is submitted at the hand-off and waits on the GPU instead of the CPU. Needs \"Prerecord the frame\". Not measured here"),
          f("KYTY_HLX_END_AT_BOUNDARY", "End the stream at the boundary", "Off", "With \"Start at the boundary\": the game's command stream ends right after the hand-off piece. Not measured here"),
          f("KYTY_HLX_EARLY_RELEASE", "Release the rest early", "Off", "The rest of the frame goes to the GPU as soon as the helper has its job, waiting there for it, instead of after the helper is done. Not measured here"),
          f("KYTY_HLX_RT", "Real-time hand-off thread", "Off", "Kyty's HLX hand-off thread (and the helper's Vulkan frame loop) at real-time priority 15. Not measured here"),
          f("KYTY_FSR3_QUEUE", "FSR 3.1.4 (Kyty) on the graphics queue", "Compute queue", "FSR 3.1.4 (Kyty) runs on the graphics queue instead of a compute queue (where it does not wait behind the game)", [
            ["graphics", "Graphics"],
          ]),
        ],
      },
    ],
  },
  {
    id: "advanced",
    title: "Advanced",
    note: "Logging and diagnostics: for chasing a problem. Several cost frame time or memory; turn them off afterwards.",
    sections: [
      {
        title: "Render resolution backends",
        flags: [
          { ...f("KYTY_RENDER_MODE_TABLE", "Render size written at start", "On", "Off: Render resolution writes nothing into the game before it starts; it renders at its own sizes"), needs: "rr_mode" },
          { ...f("KYTY_RENDER_STEP_TABLE", "Resolution step patch", "On", "Off: Render resolution leaves the game's resolution steps as the game has them"), needs: "rr_step" },
          { ...f("KYTY_RENDER_DRS_BOUNDS", "Dynamic resolution bounds", "On", "Off: Render resolution leaves the game's dynamic resolution bounds as the game sets them"), needs: "rr_bounds" },
          { ...f("KYTY_RENDER_DRS_LOCK", "Dynamic resolution: one fixed size", "Off", "Diagnostic: the dynamic resolution minimum is set to the maximum, so the game renders at one size"), needs: "rr_bounds" },
          { ...f("KYTY_RENDER_DRS_UPSAMPLING", "Upscaler writes at the screen's size", "On", "Off: with a Kyty upscaler the game's anti-aliasing step stays at the render size; the upscaler then only smooths edges and the game stretches the picture to the screen"), needs: "rr_upsampling" },
          { ...f("KYTY_RENDER_FIXED_TIER", "Fixed resolution tier", "On", "Off: Render resolution leaves the game's own Fixed Resolution setting alone"), needs: "rr_tier" },
        ],
      },
      {
        title: "Logging",
        flags: [
          f("KYTY_LOG_DEBUG_OUT", "Game debug output", "Off", "The game's debug text on stderr; a stalled reader blocks the game thread"),
          f("KYTY_LOG_STREAMING_TIMING", "Streaming timing", "Off", "Streaming and flip-ahead waits in logs/live.log every 5 s"),
          f("KYTY_LOG_VQUERY_MAX", "VirtualQuery results logged", "64", "How many VirtualQuery results go to the log", nums("0", "64", "1024")),
          f("KYTY_LOG_AMM", "AMM commands", "Off", "Every AMM command as the engine runs it"),
          f("KYTY_AMM_STATS", "AMM statistics", "Off", "AMM map commands by kind every 10 s"),
          f("KYTY_LOG_SAVEDATA", "Save data trace", "Off", "Mounts, prepares, commits, cancels, unmounts"),
          f("KYTY_UPSCALER_KEEP_TAA_LOG", "Keep-TAA shader hashes", "Off", "Each distinct shader hash at the keep-TAA hooks"),
          f("KYTY_POSTFX_STATS", "Post-processing time", "Off", "The GPU time of the post-processing pass (the Picture settings) in the log every 600 frames"),
          f("KYTY_FRAME_TIMES", "Frame times", "Off", "Every flip's time to frametimes.csv in the game's working directory (about 4 MB an hour) and fps / interval percentiles in the log every 10 s", [
            ["1", "On"],
          ]),
          {
            ...f("KYTY_STATUS_SHM", "Status panel feed", "Off", "The last 256 frame intervals in /dev/shm/kyty-status (4 KB) for the BC-250's USB status panel (kyty-screen) to show FPS and frame times. A clock read per frame; cost in a game not measured"),
            needs: "status_shm",
          },
        ],
      },
      {
        title: "Hangs and waits",
        flags: [
          f("KYTY_LONG_WAITS", "Long waits (ms)", "Off", "Logs game waits longer than this", nums("50", "100", "500")),
          f("KYTY_NATIVE_GPU_WWATCH", "Write watch", "Off", "Write watch and guest wait table; about 1.7 MB ring"),
          f("KYTY_BLACKBOX", "Black box", "Off", "Holds state at a GPU stall; needs the agent"),
          f("KYTY_BLACKBOX_HOLD_MS", "Black box hold (ms)", "3000", "How long the black box holds", nums("1000", "3000", "4000")),
          f("KYTY_BLACKBOX_COREFILTER", "Core dump filter", "Off", "Sets coredump_filter 0x31 at start"),
          f("KYTY_NATIVE_GPU_WATCH_HOOK", "External hang hook", "Off", "Runs an external hook at a stall; hook children were seen stuck"),
          f("KYTY_NATIVE_GPU_MALLOC_STATS", "Host heap in stats", "Off", "Adds the host heap counter to the periodic statistics"),
        ],
      },
    ],
  },
];

// Every offered name, for the count on a tab.
export const FLAG_NAMES = new Set(FLAG_TABS.flatMap((t) => t.sections.flatMap((s) => s.flags.map((x) => x.name))));
