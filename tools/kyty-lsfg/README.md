# kyty-lsfg

`libkyty-lsfg.so` lets Kyty run Lossless Scaling's frame generation model (LSFG) inside its presenter
(`src/graphics/presentation/window/makoFrameGen.cpp`, menu: Graphics → Frame generation → LSFG (2x)). It is a small
C interface over [MAKO Renderer](https://github.com/eugeniosegala/MAKO)'s frame generation backend (the lsfg-vk v2
backend lineage), the same backend MAKO FG's `mako-fg-host` runs on, so LSFG takes MAKO FG's presenter path in Kyty:
the same shared images and timeline, and MAKO FG's 2x pacing (`KYTY_MAKO_FG_PACE`, `_DRAW_AHEAD`, `_PACE_LEAD`).
Kyty `dlopen`s it at runtime and runs without it; the menu greys LSFG while the library or `Lossless.dll` is missing.

Interface version 2 (`klsfg_history`): a library built for an older Kyty is refused with a log line; rebuild it.

License: GPL-3.0-or-later, like MAKO. It is built separately from the emulator and is not linked into it.

## What you need

- Your own `Lossless.dll` from Lossless Scaling (Steam). Kyty looks in
  `~/.local/share/Steam/steamapps/common/Lossless Scaling/`, then `~/Lossless.dll`, or `KYTY_FRAMEGEN_LSFG_DLL`.
  Nothing of Lossless Scaling is shipped.
- MAKO Renderer's source (tested: tag `render-v5.8.0`).

## Build

    git clone --branch render-v5.8.0 https://github.com/eugeniosegala/MAKO.git
    cmake -S tools/kyty-lsfg -B build-lsfg -G Ninja -DCMAKE_BUILD_TYPE=Release -DMAKO_SOURCE=$PWD/MAKO/engine
    cmake --build build-lsfg

Put `build-lsfg/libkyty-lsfg.so` next to `kyty_emulator`, or in `~/.local/lib/kyty-lsfg/`, or point
`KYTY_LSFG_LIB` at it.

## Settings

| Variable | |
|---|---|
| `KYTY_FRAMEGEN=lsfg` | LSFG from the start (the menu's Frame generation row selects it live) |
| `KYTY_FRAMEGEN_LSFG_PERF=1` | the Performance model (cheaper) |
| `KYTY_FRAMEGEN_LSFG_FLOW` | Flow Scale, 0.25-1 (default 1) |
| `KYTY_FRAMEGEN_LSFG_HUDLESS=0` | no HUD-less feed (default: on for titles whose profile names their UI composite) |
| `KYTY_FRAMEGEN_LSFG_UI_THRESHOLD` | the HUD-less feed's UI difference, in steps of the format (default 1.5) |
| `KYTY_FRAMEGEN_LSFG_UI_DEBUG=1` | tints the pixels taken from the real frame's UI |
| `KYTY_FRAMEGEN_LSFG_TIMING=1` | the backend's GPU times every 300 frames in the log |
| `KYTY_FRAMEGEN_FP16=0` | FP32 |

With the debug control socket (`KYTY_NATIVE_GPU_CTL=1`): `framegen lsfg perf=1 flow=0.75 hudless=1`.
