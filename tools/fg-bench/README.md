# fg-bench: headless fixed-2x FSR 3 frame generation benchmark

Links the production `FrameGen::Generator` and the FidelityFX library with
synthetic native inputs (depth, motion, HUD-less colour, a 4K composite with
a HUD bar): a textured pan, a moving foreground, a static occluder. No window,
guest, compositor, inter-process waits or driver/clock controls. BC-250 only.

    cmake -G Ninja -S tools/fg-bench -B build-fg -DCMAKE_BUILD_TYPE=Release
    cmake --build build-fg
    build-fg/fg_bench FRAMES PAN [jobs|verify|sdk|plain|hdr ...]

- PAN: 0, 4, 12 or 24 px/frame. `hdr`: A2B10G10R10 + PQ input.
  `sdk`: SDK-copied history instead of the native HUD-less history.
- `verify`: FNV-1a hash of the generated image for the last 6 frames (stderr).
- `jobs`: GPU timestamp after every FidelityFX job (adds timestamps).
- `plain`: no Generator timing queries (lowest overhead, for A/B timing).
- `replay=FILE dump=OUT out=2160 fg=1440`: two real game frames instead of the
  drawn scenes, and the picture made between them. `replay.py` makes FILE from
  a capture of three frames in a row and scores OUT against the second one.
- `spv=FILE`: try a native-motion shader without rebuilding.
- CSV on stdout: recorded GPU clock (MHz, read from hwmon, never changed),
  GPU ms, Generator::Record CPU ms, submit ms, wall ms, barrier counts.

`compare.py A B DIR --pairs 8 --pan 12 --mode plain [--extra hdr]` alternates
two binaries (ABBA), keeps every raw CSV and uses only samples at the given
recorded clock (default 2230 MHz), retrying runs with too few.

Known: at pan 24, about 1 run in 6 differs in a single frame (frame 32) on
HEAD too; compare modal hashes over several runs.
