# GTA VI live render / Helix image A/B harness

Staged, isolated A/B runs for GTA VI (PPSA38500 01.002.001) at the 4K output with HLX DLSS (Model E) or HLX FSR 4,
plus two analysers. Nothing here starts the game by itself; every run is started by hand with the player present.

| File | What it does |
|---|---|
| `stage_arms.py` | Stages `OUT/` from an existing isolated arm (data, config, save copy) and the public v0.1.8 AppDir: `AppDir-public` (control, as shipped) and `AppDir-test` (only the GTA VI backend ELF and `selector-relocated.sh` replaced). btrfs reflinks; nothing outside `OUT/` is written. |
| `OUT/launch.py ARM [--check]` | A fresh run directory `runs/<arm>-<time>/` from the template (same save, same caches every time), the arm's switches written into its own profile/menu files, logs inside it. `--check` = the launcher's dry run (no game). |
| `analyze_live_log.py LOG...` | Per live step: phases and seconds, in place or restart, HLX completed at the new size, first-frame reply time; per render generation and size (with `KYTY_GTA_IMAGE_PROBE=1`): HLX share, frames that showed the unresolved scene, title-TAA waits by reason, jitter range verdict, exposure image values; the haze reasons the log can prove. |
| `compare_crops.py` | Same crops of two screenshots or screenshot sequences: luma percentiles, dark channel, RMS / local contrast, gradient, Laplacian variance, temporal std and frame change; MAE / PSNR between arms. |
| `test_live_render_ab.py` | Synthetic self-test of both analysers (no game). |

The current stage is at `~/kyty/test-runs/helix-image-live-20261213/` (`STAGE-MANIFEST.json`: both backends' SHA-256,
the save files restored before each run, the arm list).

## Arms

`<kind>-<dlss|fsr4>-<fgoff|fgon>-<1080|1440>` (start preset Performance 1080p or Quality 1440p, 4K output):

| kind | backend | switches (besides upscaler, FG, start preset; live render + live FG on in all) |
|---|---|---|
| `pub` | public v0.1.8 core `4a058ec2…` (control) | none |
| `test` | this branch | `KYTY_GTA_IMAGE_PROBE=1` (read-only) |
| `inplace` | this branch | probe + `KYTY_GTA_LIVE_INPLACE=1` |
| `maskoff` | this branch | probe + `KYTY_GTA_TAA_MASK=0` |
| `nodespeckle` | this branch | probe + `KYTY_HLX_DESPECKLE=0` |
| `srgb` (FSR 4 only) | this branch | probe + `KYTY_HLX_COLOR_TRANSFER=srgb` |

## Procedure

Same save, same spot, same time of day and weather (pause the clock if possible), camera still; wait 10 s after
every change before a screenshot (eye adaptation settles), one screenshot per state plus a 2 s burst (`grim` every
0.25 s) for the temporal metrics. One knob per pair; alternate arm order (A B B A).

1. **T1 start vs step (same final size).** `test-<up>-fgoff-1080` at 1080 (S1) against `test-<up>-fgoff-1440` stepped
   live to Performance (S2). Then the same pair with `inplace-…`.
2. **T2 down and back.** `test-<up>-fgoff-1080`: S1 at 1080, PS menu → Ultra Performance (720), S2, PS menu →
   Performance, S3. S1 vs S3 must match (same size, same upscaler); S2 shows 720. Then `inplace-…` and `pub-…`.
3. **FG.** Repeat 1-2 with `fgon`.
4. **Inputs.** `maskoff-…` and `nodespeckle-…` vs `test-…` at 1080 and after a step to 720; `srgb-fsr4-…` vs
   `test-fsr4-…`.

After each run:

```
python3 -I analyze_live_log.py RUN/game.log RUN/upscaler-events.jsonl --json RUN/summary.json   # --hdr for an HDR run
python3 -I compare_crops.py --a A.png --b B.png --crop 1664,824,512,512 --crop 1664,120,512,512
python3 -I compare_crops.py --seq-a burstA/ --seq-b burstB/
```

Frame times: `RUN/frames.csv` (same window in both arms).

## Reading the results

- "HLX at the new size" needs a `menu_resolution` event with the new render size and output 3840x2160 and, with the
  probe, an HLX share near 1 at that size. A step that looks lower-resolution but shows `wait_size` dominating ran
  on the title's TAA (that is what upstream 27334cf7 does after every live step).
- `lost` > 0: frames whose TAA was skipped but whose composite did not take HLX's output; they showed the jittered,
  unresolved scene.
- Jitter verdict other than `ok` at a size: the forwarded jitter is outside the ±0.5 px a Halton sequence spans, i.e.
  a unit conversion error at that size.
- Exposure: `format`/`size` confirm the 1x1 image; `last/min/max` over a window show whether it moves with eye
  adaptation (channel 0 only, or more). It is never given to HLX.
- `hdr_flags_on_sdr`: HLX was created with HDR or auto exposure on an SDR run (expected `0x58`, `0x158` with the
  srgb arm); HelixSR's `HLX_FSR.log` prints the same flags.
- Haze proxies rise together (dark channel, p01) while contrast and gradient fall; a single metric moving alone is
  more likely a scene difference.
