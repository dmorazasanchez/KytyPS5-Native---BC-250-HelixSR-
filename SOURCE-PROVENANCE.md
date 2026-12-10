# v0.1.5 upstream integration

The consolidated fast and serial cores were compiled from ec216b253a2d24816de677b8a3df8cfbbf6f5f08 (Git tree 95e6137e15b30843fe08ff71aaedfb65907aa84a) with Clang Release, native upscaler and portable libm enabled, ZAR LZ4 enabled, and KYTY_ZARCHIVE_FAST respectively ON and OFF. The final source snapshot adds release metadata only. The previous v0.1.4 package supplies the unchanged launcher, compatibility routes, dependencies and helpers. MastaG upstream changes 03b3005f, 084f2a0d, 2c9c6ec9 and 16d6306e are cherry-picked or adapted with attribution in the integration history. The original trainer plugin is not redistributed; the existing verified official download and offline checks are retained. The source archive includes integrated source, build scripts and pinned gitlinks; earlier inherited binary provenance follows.

# v0.1.4 hotfix

The fast and serial consolidated cores are rebuilt from d910b180e8d91334cef3f2377730459879ed2ee2. Historical compatibility executables and helpers are unchanged from v0.1.3. Original dependency and license information follows.

# 0.1.3 source provenance reconciliation

The public source snapshot has exactly the packaged Git tree. Its public commit is `08b86013e07a2db140496ecc42521472880746fb`; local packaging commit `3cebecd200cab577ee6be4efd724725b7a48ba50`, tree `35667e9737163ce97bd7b2cfa97b7c5f3c029700`. Core and launcher compiled from `c034ab98a3c27dca5dfde60b439c3e346e8c46ee`. The public snapshot is a new commit with identical tree and previous public main as parent, avoiding unrelated private history.

## Byte-identical inherited executables

| Component | SHA-256 | Previously published matching releases |
|---|---|---|
| `kyty_emulator_archive_compat` | `5f6d76fc3c33ddae07382dd723c3eedd1611e44025e7e348a3d933d3837bed62` | Rebuilt from current source |
| `kyty_emulator_astro` | `ce11e3343764e3539d1a78f7d469c98a5a2d5b4aac44d368aaf2e7a4098cb624` | 0.1.0, 0.1.1 |
| `kyty_emulator_audio` | `8523b837ec208019712982991b20b3e4c30d6818d563f531b4c4a004fe8bb661` | 0.1.0, 0.1.1 |
| `kyty_emulator_auto_upscaler` | `ce11e3343764e3539d1a78f7d469c98a5a2d5b4aac44d368aaf2e7a4098cb624` | 0.1.0, 0.1.1 |
| `kyty_emulator_fast` | `2328fcf519c33f9c744a8c994ddb5f8a6e48f5fbc605c72e725bef2882e63941` | 0.1.0, 0.1.1 |
| `kyty_emulator_fast_guard` | `69bf77dea5556cd8f16a33326b1c1bc4f2fe5cf261420b0667bab72d16ea97c7` | 0.1.0, 0.1.1 |
| `kyty_emulator_gta_vi` | `3dae28f72a147fab119ee5fd96072089ae3c5cf1cd34b16aeedc546414425470` | Rebuilt from current source |
| `kyty_emulator_guard` | `8523b837ec208019712982991b20b3e4c30d6818d563f531b4c4a004fe8bb661` | 0.1.0, 0.1.1 |
| `kyty_emulator_launcher_taa_fg` | `ce11e3343764e3539d1a78f7d469c98a5a2d5b4aac44d368aaf2e7a4098cb624` | 0.1.0, 0.1.1 |
| `kyty_emulator_mastag_reference` | `2c5b466a4d04331f4353b22ceb9b72da8173b552252f2373afea60e9d8374b71` | 0.1.0, 0.1.1 |
| `kyty_emulator_native` | `3dae28f72a147fab119ee5fd96072089ae3c5cf1cd34b16aeedc546414425470` | Rebuilt from current source |
| `kyty_emulator_native_upscaler` | `ce11e3343764e3539d1a78f7d469c98a5a2d5b4aac44d368aaf2e7a4098cb624` | 0.1.0, 0.1.1 |
| `kyty_emulator_superkeka-dev_reference` | `2cf92da659348016451ae491a6529dbe871339cc92f24073903d8102902ceb97` | 0.1.0, 0.1.1 |
| `kyty_emulator_upscaling` | `ce11e3343764e3539d1a78f7d469c98a5a2d5b4aac44d368aaf2e7a4098cb624` | 0.1.0, 0.1.1 |

## Corresponding source and build records

- Current exact source: https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/tree/v0.1.3 and attached source archive. The 14 gitlinks pin the dependency revisions; build scripts and original license notices are retained.
- Historical source and build records: https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/download/v0.1.0/KytyPS5-Native-BC-250-0.1.0-source-and-build-records.tar.gz — SHA-256 `3fde2c20a1d9ee0ca645da931871e7edb40cccdd7718f77d06cc4b4076f4e129`.
- Prior published audit: https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/download/v0.1.0/SOURCE-PROVENANCE.md. It records the recovered original compatibility link, reproduced executable byte for byte, all 244 link inputs hashed, eight exact targeted object matches and two matching after debug metadata removal. Historical snapshots, patches, pinned submodule sources and earlier archives accompany that release. Not every inherited object or third-party binary has independently been rebuilt cleanly.
- The unchanged helper identities match 0.1.1; see https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/tag/v0.1.1 and its source attachment. Reference package versions and recipes are preserved in original provenance records.

This reconciliation supersedes older pending-provenance language inside the previously tested AppImage and TAR. No executable changed after validation. The original BasicMenu release is downloaded separately and verified, with its authors terms retained. Third-party patch metadata preserves original credits and source links; the project maintainer confirmed the earlier redistribution review. The two main upstream patch repositories do not specify standard SPDX licenses, so no additional license grant is asserted.
