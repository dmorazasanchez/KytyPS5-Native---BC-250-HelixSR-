// Kyty's switches the flag manager offers: those of the README's switch reference (checked against the
// source there), in tabs and sections. Each has the values it is offered with; "default" is what Kyty
// does without the switch. Frame generation and the switches that take a path (hang dump directory,
// write-watch file, black-box directory) are left to the env file.

export type Opt = [value: string, label: string];
export interface Flag {
  name: string;
  label: string;
  desc: string;
  def: string;
  opts: Opt[];
}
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
          f("KYTY_THREAD_RT", "Real-time priorities", "Off", "Game threads at real-time priority. 1 of 3 Wolverine runs with it froze"),
        ],
      },
      {
        title: "Synchronisation",
        flags: [
          f("KYTY_SYNC_FASTPATH", "Lockless sync fast path", "Off", "Event flag waits and semaphores skip the lock while no thread is queued"),
          f("KYTY_EQUEUE_WAKE_ALL", "Wake every event-queue waiter", "Off", "Adding or triggering an event wakes all threads waiting on the queue"),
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
          f("KYTY_NATIVE_GPU_PS5_REGS", "PS5 register settings", "hqd,kfd_gds,shmem", "Register settings applied in native mode; align also sets DWORD alignment (SAROS)", [
            ["hqd,kfd_gds,shmem", "Standard"],
            ["hqd,kfd_gds,shmem,align", "Standard + align"],
          ]),
          f("KYTY_NATIVE_GPU_ATOMIC_ALIGN", "Align buffer atomics", "Off", "Atomics at unaligned offsets get an aligned offset; the fallback for align", [
            ["1", "In place"],
            ["2", "Through stubs"],
            ["0", "Off"],
          ]),
          f("KYTY_NATIVE_GPU_POPS_SLEEP", "Pixel-ordering wait sleep", "0", "Lengthens the sleep in ordered pixel shader wait loops. Wolverine needs 64 against a GPU hang", nums("0", "16", "64", "256")),
        ],
      },
      {
        title: "Memory mapping",
        flags: [
          f("KYTY_NATIVE_GPU_VA_DEFER", "Deferred page-table updates", "On", "Mapping calls return before page tables are updated. Off on Ghost of Yotei (stutter)"),
          f("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP", "Flush compute VMIDs on map", "Off", "After a mapping change, also invalidate compute queues. Costs frame time; SAROS uses 1", [
            ["1", "While compute work queued"],
            ["2", "Always"],
            ["0", "Off"],
          ]),
          f("KYTY_NATIVE_GPU_RELEASE_ACKED", "Release acknowledged buffers", "Off", "Retired buffers are released without a new flush"),
          f("KYTY_NATIVE_GPU_HANDLES_CACHE", "Cache the handle list", "Off", "Reuses the last resident-handle list while nothing changed"),
        ],
      },
      {
        title: "Native presentation",
        flags: [
          f("KYTY_PRESENT_TILED_IMPORT", "Import tiled buffers", "Off", "Read eligible display buffers directly at the end of the frame. Falls back to detiling."),
          f("KYTY_PRESENT_DCC_IMPORT", "Import DCC buffers", "Off", "Requires patched BC-250 RADV. Keeps a fresh plain copy for fallback.", [
            ["0", "Off"], ["1", "Show import"], ["2", "Bind only"],
          ]),
          f("KYTY_PRESENT_DCC_COMPARE", "Compare DCC pixels", "Off", "Show the plain copy and compare with the imported pixels every N flips.", nums("0","1","60","600")),
          f("KYTY_PRESENT_IMPORT_GTT", "Import buffers in GTT", "Off", "Use system memory for presentation imports. Direct scan-out still uses VRAM."),
          f("KYTY_LIVE_RENDER_SCALE_SYNC", "Reset at frame check", "On", "PPSA38500 live resize waits for the render thread. Off uses the legacy reset."),
        ],
      },
      {
        title: "Command stream",
        flags: [
          f("KYTY_NATIVE_GPU_TYPED_BASES", "Keep indirect draw bases", "On", "Indirect draws keep the game's bases; off gives superkeka's form"),
          f("KYTY_NATIVE_GPU_LABEL_AHEAD", "Run labels as written", "Off", "Labels a wait depends on run in the order written. Behind an earlier GT7 freeze"),
          f("KYTY_NATIVE_GPU_STREAM_SLICE", "Slice open streams", "Off", "Long graphics streams are cut at chunk boundaries"),
          f("KYTY_NATIVE_GPU_REWIND_RELEASE", "End stream before rewind waits", "Off", "Ends the open stream before inlining sleeps on a rewind wait"),
          f("KYTY_NATIVE_GPU_PICK_CURSOR", "Rotating slot cursor", "Off", "Submission slots are searched from a rotating start"),
          f("KYTY_NATIVE_GPU_SPIN_PACER", "GPU spin pacer", "Keep", "Leaves out a game's GPU frame-pacer dispatch. Wolverine skips it", [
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
        ],
      },
      {
        title: "Presentation",
        flags: [
          f("KYTY_FLIP_AHEAD", "Flip ahead", "Off", "A flip's copy is queued right behind its frame. Effect not measured"),
          f("KYTY_VBLANK_LEAD_MS", "Vblank lead (ms)", "0", "How early the game hears of the next vblank", nums("0", "2", "4", "6")),
          f("KYTY_VO_KEEP_DCC", "Keep compression on re-registered buffers", "Off", "A video-out buffer registered again keeps its DCC state"),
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
          f("KYTY_AMPR_SINGLE_POLLER", "Single poller", "Off", "One waiting worker polls, the others sleep"),
          f("KYTY_AMPR_OWNER_LOOKUP", "Resolve buffer owners", "Off", "Map commands are matched to the command buffer that owns the buffer"),
          f("KYTY_APR_DIRECT", "Direct reads", "Off", "Game data read with O_DIRECT, bypassing the page cache"),
          f("KYTY_ZAR_DONTNEED", "Drop archive cache", "On", "Ask Linux to release cached pages every 64 MiB read from archives of at least 256 MiB."),
          f("KYTY_APR_LOOKAHEAD", "Read look-ahead", "2", "More game-data reads in flight at once, so slow storage overlaps them. 2 cut SAROS's startup slow frames by about 20 % from a USB drive; other titles not checked", [
            ["1", "Past completion writes"],
            ["2", "Also next submissions"],
            ["3", "Also past met waits"],
            ["0", "Off"],
          ]),
          f("KYTY_APR_WORKERS", "Read threads", "8", "Threads that run game-data reads", nums("4", "12", "16")),
          f("KYTY_AMM_APR_ORDER", "Ordered map and read", "On", "Overlapping maps and reads wait for each other. Off on Wolverine (black screen otherwise)"),
        ],
      },
      {
        title: "GPU memory reclaim (AMM)",
        flags: [
          f("KYTY_AMM_RESIDENT_PACK", "Reclaim GTT", "Off", "Packs resident blocks to free GTT memory"),
          f("KYTY_AMM_DEMOTE", "Demote unused blocks", "Off", "Blocks not used lately are moved out of VRAM"),
          f("KYTY_AMM_VA_BATCH", "Batch address updates", "Off", "Address-space updates are sent in batches"),
        ],
      },
      {
        title: "Host memory",
        flags: [
          f("KYTYPS5_OOM_ADJ", "Out of memory: keep the game", "Off", "Optional OOM-kill preference; may protect Kyty and its display at the expense of other applications. Adds no RAM. Needs non-interactive privilege to lower scores.", [
            ["-250", "Prefer game (-250)"], ["-500", "Protect game (-500)"], ["-900", "Strong protection (-900)"],
          ]),
          f("KYTY_MALLOC_MMAP_THRESHOLD", "Allocator mmap threshold", "glibc's", "Fixes glibc's threshold. SAROS kept 20-70 MiB freed memory instead of 433 MiB", nums("1M", "4M", "16M", "32M")),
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
          f("KYTY_AUDIO2_PUSH_WAIT_SLOT", "Wait for a free audio slot", "Off", "A synchronous AudioOut2 push returns only once a queue entry is free"),
          f("KYTY_ACM_ASYNC", "Audio codec on its own thread", "Off", "ACM batch jobs run on a thread of their own"),
        ],
      },
      {
        title: "Video playback",
        flags: [
          f("KYTY_AVPLAYER_THREADS", "Decoder threads", "4", "Threads for in-game videos. SAROS 4K video falls behind with 1", nums("1", "2", "4", "8")),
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
          f("KYTY_AVPLAYER_LOOP_TIMESTAMPS", "Loop time stamps", "On", "Video time stamps keep counting when a video loops; Off starts them again at 0 (Silent Hill: The Short Message's menu ran out of memory with Off)"),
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
          f("KYTY_PAD_FOLLOW", "Player 1 follows the pad in use", "Off", "Player 1 moves to the controller that connected or was used last", [
            ["connect", "On connect"],
            ["input", "On input"],
            ["off", "Off"],
          ]),
          f("KYTY_PAD_TRACKPADS", "Two trackpads", "Split", "A pad with two trackpads splits the touch pad left and right, or uses the left one for all", [
            ["split", "Split"],
            ["single", "Single"],
          ]),
          f("KYTY_DUALSENSE_BT_HAPTICS", "DualSense haptics over Bluetooth", "On", "Sends the HD-haptics stream to a Bluetooth DualSense"),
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
          f("KYTY_NET_OFFLINE_ISOLATE", "Isolate offline games", "Off", "While the network is set as not connected, the game cannot reach outside the PC"),
        ],
      },
      {
        title: "Save data",
        flags: [
          f("KYTY_SAVEDATA_TRANSACTIONS", "Save transactions", "Off", "A cancelled save restores the copy taken before it"),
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
          f("KYTY_UPSCALER_COMPOSITE_KEEP_TAA", "Keep TAA on the composite route", "Off", "Keeps the game's TAA every frame on the composite route"),
        ],
      },
      {
        title: "HLX helper",
        flags: [
          f("KYTY_HLX_SKIP_GUARD", "Skip list: drop stale lines", "Off", "HLX FSR 4 leaves out a shader set for good once a game ended while that set was being built (HelixSR's HLX_FSR_skip.txt); a slower set then runs (PPSA38500: 10.4 instead of 5.0 ms a frame). On: at the game's start, lines written under another vkd3d-proton (d3d12core.dll) than the one in use are dropped, the file kept as a backup first (every backup kept); lines for the one in use stay. Nothing changes while an HLX helper runs"),
          f("KYTY_HLX_SKIP_RETRY", "Skip list: one more try", "Off", "Retry a same-runtime FSR4 shader tier once; keep backups, retain repeated failures, and never edit the list while a helper is active."),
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
        title: "Logging",
        flags: [
          f("KYTY_LOG_DEBUG_OUT", "Game debug output", "Off", "The game's debug text on stderr; a stalled reader blocks the game thread"),
          f("KYTY_LOG_STREAMING_TIMING", "Streaming timing", "Off", "Streaming and flip-ahead waits in logs/live.log every 5 s"),
          f("KYTY_LOG_VQUERY_MAX", "VirtualQuery results logged", "64", "How many VirtualQuery results go to the log", nums("0", "64", "1024")),
          f("KYTY_LOG_AMM", "AMM commands", "Off", "Every AMM command as the engine runs it"),
          f("KYTY_AMM_STATS", "AMM statistics", "Off", "AMM map commands by kind every 10 s"),
          f("KYTY_LOG_SAVEDATA", "Save data trace", "Off", "Mounts, prepares, commits, cancels, unmounts"),
          f("KYTY_UPSCALER_KEEP_TAA_LOG", "Keep-TAA shader hashes", "Off", "Each distinct shader hash at the keep-TAA hooks"),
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
