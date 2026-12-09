# Per-game defaults

The launcher merges `<TITLE ID>.json` after the global settings and before the player's own settings for that game,
so these are starting values the player can change in the game's settings.

| File | Game (version tested) | Defaults |
|---|---|---|
| PPSA26344.json | Ghost of Yōtei 02.002.000 | HLX FSR 4, Quality preset, 4K output, FSR 3 frame generation |
| PPSA21567.json | ASTRO BOT 01.018.000 (EU) | HLX FSR 4, Quality preset (1440p -> 4K), frame generation off |
| PPSA07631.json | SAROS | `KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP=1` and `KYTY_NATIVE_GPU_ATOMIC_ALIGN=auto` (mode 1 and kernel alignment with shader fallback, both off elsewhere) |
| PPSA01341.json | Demon's Souls 01.007.000 | Scream assertion recovery on |
| PPSA03671.json | Marvel's Wolverine 01.001.005 | HLX FSR 4, Balanced preset (Fidelity 2176x1224, Performance 1408x792; with frame generation every preset renders Fidelity at most 1920x1080), 4K output, FSR 3 frame generation |
| PPSA38500.json | Grand Theft Auto VI 01.002.001 | HLX FSR 4, Performance preset, 4K output, FSR 3 frame generation, FIFO, native ray tracing |
