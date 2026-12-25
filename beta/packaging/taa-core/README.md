# The TAA core of 0.2.0

The package has two current emulator cores:

| Executable | Source | Runs |
|---|---|---|
| `kyty_emulator_native`, `kyty_emulator_gta_vi` (the same file) | this branch | every game with its own upscaler, and HelixSR / frame generation on a game's PSSR inputs |
| `kyty_emulator_taa` | tag `v0.1.9` plus the two patches in this folder (branch `release/v0.2.0-taa-core`) | HelixSR and FSR 3 frame generation on a game's own TAA or FSR 3 inputs |

The main core runs the game's GPU command buffers in place (Superkeka's direct backend). HelixSR and frame generation have to insert
their own work at the right point of a frame, and on that backend this exists for the PSSR route only so far. Without a second
core, games like ASTRO BOT or Demon's Souls would have lost HelixSR and frame generation. `selector-relocated.sh` picks the core at
each start and gives the TAA core the settings 0.1.9 used.

`title-profiles/` here is what this core reads (in the package: `upscalers/title-profiles`): the profiles as they were before the
2026-12-25 merge. The main core's are in `beta/title-profiles` (in the package: `title-profiles`), in a newer format without
fields this core still needs (`calibrate`, `history`, `framegen_cadence`). `main-core-env.py` hands them over.

The patches:

1. `0001`: the fix for a GPU lock-up after 61 empty stream closes in a row, which 0.1.9 has as well.
2. `0002`: the build option that links the C++ runtime into the executable, so that it starts on systems from glibc 2.38 on.

## Build it

```bash
git worktree add ../kyty-taa-core v0.1.9 && cd ../kyty-taa-core
git am ../KytyPS5-Native/beta/packaging/taa-core/*.patch      # or: git checkout release/v0.2.0-taa-core
git submodule update --init --recursive
cmake -S . -B build-taa -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DKYTY_NATIVE_UPSCALER=ON -DKYTY_ZARCHIVE_FAST=ON -DKYTY_ZARCHIVE_LZ4=ON -DKYTY_PORTABLE_LIBM=ON \
  -DKYTY_STATIC_CXX_RUNTIME=ON -DKYTY_BUILD_LAUNCHER=OFF
cmake --build build-taa --target kyty_emulator
```
