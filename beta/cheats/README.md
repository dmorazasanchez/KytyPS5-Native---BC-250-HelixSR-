# Bundled cheats

`build-cheats.py` turns the files in this folder into one cheat file per game and version in `beta/patches/`.
The package copies those to `<data>/runtime/_Patches`. The launcher uses that file when a game has no patch file
of its own, and the in-game menu (PS / F10) shows the same entries.

## Rules

- Every entry ships **off**.
- `curated/` comes first and keeps its entry names, so choices made in 0.1.0 carry over.
- Community entries get their author's name in brackets.
- An entry is left out when:
  - its original bytes differ from the executable;
  - its code cave lies outside code or data, or isn't empty;
  - it needs an entry that was left out (a Master Code and its ↳ entries go together);
  - it writes bytes that an earlier file's entry writes;
  - it writes bytes that the launcher's render presets write (ASTRO BOT, Marvel's Wolverine).

  Reasons are in `BUILD-REPORT.txt`.
- Entries of the same file that write the same bytes are alternatives. They carry a `conflicts` list; turn on only one.
- Updating: `prepare-runtime.py` merges a new bundle into the user's file:
  - on/off choices carry over by name (or by identical writes);
  - entries the user added stay;
  - the previous file goes to `_Patches/.backup/`.

  A user file with other address options (for example a VI-Patch file) is not touched; the bundle goes next to it
  as `<name>.json.new`.

## Sources

| Folder | Source | Games |
|---|---|---|
| `curated/` | shipped since Beta 5: Wander SHN and Yharnam MC4 ports, our Yōtei uncapped-FPS patch | Demon's Souls, Ghost of Yōtei |
| `hen-cheats-collection/` | https://github.com/TeeKay87/HEN-Cheats-Collection (`cheats/json`, `mc4`, `shn`), fetched 2026-12-06 | all five |
| `kytyps5-modules/` | https://kytyps5.github.io/KytyPS5-Modules/ (`index.min.json`, sha256 checked), fetched 2026-12-06 | ASTRO BOT |

Original files are kept byte for byte. Authors are credited in each output file (`credits`, `sources`, and the
bracket in each entry name).

## Rebuild

The executables are the games' own `eboot.bin` (decrypted SELF or ELF). They aren't in the repository.

```
R=(); for f in beta/astro-templates/astro-*-render.json; do R+=(--reserve PPSA21567=$f); done
for p in ultra_quality quality balanced performance ultra_performance; do
  beta/title-profiles/wolverine-render-preset.py $p /tmp/w-$p.json; R+=(--reserve PPSA03671=/tmp/w-$p.json)
  beta/title-profiles/wolverine-render-preset.py $p /tmp/w-$p-fg.json --framegen; R+=(--reserve PPSA03671=/tmp/w-$p-fg.json)
done
python3 -I beta/cheats/build-cheats.py "${R[@]}" \
  --verify PPSA01341=<Demon's Souls 01.007.000 eboot> --verify PPSA03671=<Wolverine 01.001.005 eboot> \
  --verify PPSA21567=<ASTRO BOT 01.018.000 eboot> --verify PPSA26344=<Yōtei 02.002.000 eboot> \
  --verify PPSA38500=<GTA VI 01.002.001 eboot> > beta/cheats/BUILD-REPORT.txt
```

Verified against these executables (sha256 prefixes):

| Game | Executable |
|---|---|
| Demon's Souls | d499226cdc4b |
| Wolverine | 3f15c99ec93a |
| ASTRO BOT | 3f6873c9aa02 |
| Yōtei | 0c5377bb5fa7 |
| GTA VI | f32c890c6adf |

The full hash of each is in each output file (`verified_executable_sha256`).
