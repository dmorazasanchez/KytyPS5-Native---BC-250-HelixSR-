# Compatibility, game library and archives

[← Project README](../README.md) · [Documentation index](../README.md#documentation)

## Library and archives

**ZAR, Fast ZAR and LZ4 are integrated into the consolidated release.** Fast and serial describe the read path; Zstandard and KYL4/LZ4 describe the archive codec. Changing the extension or switching the reader does not convert an archive. There is no guarantee that LZ4 makes every game faster: storage bandwidth, compression ratio, CPU cost, cache behavior and the title's streaming pattern all matter.

| Input | Parallel reader | Compatibility reader |
|---|---|---|
| Extracted game directory with `eboot.bin` | Yes | Yes |
| Standard ZArchive with Zstandard blocks, `.zar` | Yes | Yes |
| KYL4 ZArchive with LZ4 blocks, `.zar`, `.lz4.zar`, or `.lz4` | Yes | Yes |

The two readers are available with the consolidated backend. **Parallel (Zstd / KYL4)** is the default and coalesces reads of compressed blocks. **Compatibility (serial)** reads the same formats through a simpler I/O path. Use the serial reader if you are investigating archive errors or streaming problems. The **Compatibility performance profile** and the **Compatibility archive reader** are separate settings.

The launcher reads title, version and artwork directly from a supported archive, including a game inside a nested directory. It caches the selected metadata and hands the original archive plus its nested path to the core. Archives can remain on an external drive. If a drive's mount path changes, add the library again under its new path. A standalone LZ4 stream needs conversion to a KYL4 ZArchive. Choose the consolidated backend for KYL4. The reference executables accept extracted games and their supported standard ZArchive inputs.

### Create an archive

Use legally obtained, supported game data. Exzap ZArchive writes a standard archive from an extracted directory. Packwright 1.4.3 can stream supported PS5 debug packages into standard ZArchive without first creating a complete extracted game directory. Check the generated archive before relying on it.

```bash
zarchive /path/to/extracted-game /path/to/game.zar
packwright convert /path/to/supported-debug.pkg --to zar -o /path/to/game.zar
packwright verify /path/to/game.zar
```

A KYL4 archive needs a writer that explicitly emits the KYL4 format. The file extension alone does not change the codec. In **0.1.2**, the launcher includes an integrated **Archive Converter** (Folder ↔ ZAR ↔ KYL4 with SHA-256 verification and profile/Steam shortcut migration). [Exzap ZArchive](https://github.com/Exzap/ZArchive) · [Packwright 1.4.3](https://github.com/itsmemac/Packwright/releases/tag/v1.4.3)

### Updates, DLC and patches

There is no verified one-click PKG update installation or separate update-archive overlay. Use a supported, legally obtained game directory or archive with applicable update contents already merged; delta updates can require a dedicated tool. Back up the base game and saves first. Add the resulting game to the library again if its path changes. DLC recognition and version-checked patches depend on the title and backend; a different executable hash can disable previously applicable patches or reconstruction profiles.

Use a game's settings to inspect the available patches and cheats or import a compatible JSON/XML patch. Only use version-matched patches; an option appearing in the launcher does not prove that the patch is compatible with every build. Keep game modifications independent of performance experiments.

## Tested for 0.2.0

The README lists [what was played or started with this version](../README.md#tested-games); the [validation report](../VALIDATION-0.2.0.md) has the details. The rest of this page describes earlier versions.

## Tested games and compatibility

The following covers and gameplay observations summarize tested titles on BC-250. Live `0.1.2` BC-250 validation on kernel `7.3.7-2.481-cachyos-bc250` verified **Ghost of Yōtei**, **Demon's Souls**, **Marvel's Wolverine**, and **ASTRO BOT** on the **consolidated `0.1.2` core** with Helix FSR 4, native FSR 3.1 FG (where enabled), and per-game zswap shrinker management (`0` GPU faults, `0` OOMs, clean shutdown). See [VALIDATION-0.1.2.md](../VALIDATION-0.1.2.md) for measured steady-state gameplay runs and limits.

| Game | Historical gameplay observations |
| --- | --- |
| <a href="https://www.playstation.com/en-us/games/astro-bot/"><img src="https://image.api.playstation.com/vulcan/ap/rnd/202406/0500/8f15268257b878597757fcc5f2c9545840867bc71fc863b1.png?w=400" width="96" height="96" alt="ASTRO BOT cover"></a><br>**ASTRO BOT** | 60 FPS. Helix improved image quality in my test. |
| <a href="https://www.playstation.com/en-us/games/demons-souls/"><img src="https://image.api.playstation.com/vulcan/img/rnd/202011/1717/GemRaOZaCMhGxQ9dRhnQQyT5.png?w=400" width="96" height="96" alt="Demon’s Souls cover"></a><br>**Demon’s Souls** | Performance ran at 60 FPS. Cinematic ran at 30 FPS, or 60 FPS with frame generation. Helix improved image quality in my test. |
| <a href="https://www.playstation.com/en-us/games/ghost-of-yotei/"><img src="https://image.api.playstation.com/vulcan/ap/rnd/202607/2723/890df32c227f619c5bd80e9f34ba2be53d0fea4b1615adee.png?w=400" width="96" height="96" alt="Ghost of Yōtei cover"></a><br>**Ghost of Yōtei** | Performance ran at 60 FPS. Quality and Ray Tracing each ran at 30 FPS, or 60 FPS with frame generation. |
| <a href="https://www.playstation.com/en-us/games/marvels-wolverine/"><img src="https://image.api.playstation.com/vulcan/ap/rnd/202605/2215/a69481c5fa50fe19f42896d84fb7cbf37ab8646801a93322.png?w=400" width="96" height="96" alt="Marvel’s Wolverine cover"></a><br>**Marvel’s Wolverine** | Performance ran at 60 FPS. Fidelity ran at 30 FPS, or 60 FPS with frame generation. I played past the spot that previously crashed. |

### Title profiles shipped in 0.1.2

The following are starting choices from the release's actual title-default JSON files, not fixed requirements. Global settings, per-game choices, executable/version checks and runtime component availability determine the effective route. In particular, optional HLX and FG may fall back.

| Game | Title ID / historical tested version | Starting title profile and notes |
| --- | --- | --- |
| **Ghost of Yōtei** | PPSA26344 / 02.002.000 | Consolidated 0.1.2 core, HLX FSR 4 + FSR 3.1 FG, per-game zswap `Auto → Y`; earlier work addressed additional-content loading, video frame size and reserved VMID behavior. |
| **Demon's Souls** | PPSA01341 / 01.007.000 | Consolidated 0.1.2 core (promoted after controlled A/B verified locked 30 → 60 FPS with Helix FSR 4 + FSR 3.1 FG vs legacy FG pause), Scream assertion recovery, per-game zswap `Auto → Y`, live Graphics Settings (`KYTYPS5_LEGACY_UPSCALER_BACKEND=1` preserves 0.1.0 fallback). |
| **ASTRO BOT** | PPSA21567 / 01.018.000 (EU) | Consolidated 0.1.2 core, HLX FSR 4 Quality (1440p → 4K), Frame Generation Off; hardware LOD reports restored (`kyty-lodhw`); exact executable matching for manual reconstruction presets. |
| **Marvel's Wolverine** | PPSA03671 / 01.001.005 | Consolidated 0.1.2 core (`KYTY_AMM_APR_ORDER=0`, `KYTY_NATIVE_GPU_SPIN_PACER=skip`), HLX FSR 4 Balanced + FSR 3.1 FG + 13-setting live Graphics Settings menu (`KYTYPS5_LEGACY_UPSCALER_BACKEND=1` preserves 0.1.0 fallback). |

For other title versions, do not assume these choices or patches work; start game-native with frame generation off. Historical observations such as 30 rendered / 60 displayed FPS do not mean this release maintains that rate in every scene.

### Recommended starting test for demanding titles

Start with Dmorazasanchez, the consolidated Parallel archive reader, 1080p Performance reconstruction to 4K, and frame generation **Off**. After confirming the game and Vulkan reconstruction are stable, try native FSR 3.1 2× and the default corrections. Use FIFO as an initial presentation mode, where appropriate. Balanced and Quality require more resources; compare with FG disabled before increasing render resolution. Verify effective native RT, archive-reader, mapping and reconstruction selections from the log rather than assuming an option saved in the UI is active.

If textures load late or disappear, compare the serial archive reader, APR settings and native rendering before changing multiple things. LZ4 is not a universal cure. Current GEM_VA2 kernel research is not part of this release.
