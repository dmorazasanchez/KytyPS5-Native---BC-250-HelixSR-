# KytyPS5 Native BC-250 0.1.0 source provenance

KytyPS5-Native traces back to Superkeka's native project and the original Kyty contributors. Version 0.1.0 packages the Beta 16 development line and retains the public project history.

| Component | Origin |
|---|---|
| Beta 16 source baseline | `110a59c61bb666f887bb7d3009a1c9bb400f0840` |
| Beta 12 public baseline | `b5fb2729e5cb3c2a9535a68b1655fe3974e528a2` |
| Consolidated Neon object build base | `a5473df171b1e1214ceffca48a323fb89121c0bc`, with selected object substitutions carried forward from Beta 12–16 |
| MastaG integrations | The Beta 12 snapshot includes `018752a7bed2ad154c16e2c5e899d44349afcaf8`. Beta 15 incorporates APR defaults from `5ced39cff` |
| ZArchive | Exzap/ZArchive `d2c717730092c7bf8cbb033b12fd4001b7c4d932` with the reader patches under `3rdparty/patches` |
| Zstandard | facebook/zstd `f8745da6ff1ad1e7bab384bd1f9d742439278e99` |
| MastaG reference input | Package `kytyps5-native-git` version `20261203.r4809.ga579aaa-90`, MastaG revision `a579aaad790ee358f6e4a08728199330058b937c`, packaging revision `619879d6a58cfeb745812da66d81bb11f69bf5bc` |
| Superkeka Dev reference input | Upstream nightly `nightly-2026-12-01-6291131`, revision `62911313d595505aef5b58e40dbbd35911b81d5a` |
| Unchanged legacy audio and Fast inputs | The candidate audio, guard, Fast and Fast Guard hashes match the manifest from the public Beta 11 release. Its source archive carries the prior packaging and integration records. |
| Compatibility upscaler and Astro input | Relink from compatibility build base `5d25be8f968319feb85494cb97bdf9547cd21bf0` and menu worktree at `c66e93212f045bfee97c4cb510e2c8cd59f74fe3`, with additional working-tree modifications |
| Launcher | SharpEmu-derived source under `beta/launcher` |
| Runtime registry and odes | `beta/packaging/runtime-settings.json` and `beta/packaging/tributes` |

The release source contains the current consolidated code, launcher, settings registry, build switches, staging scripts, and unmodified contributor odes. For the supplied incremental native build, some older objects precede the source baseline and the Beta 16 compatibility graphics relink used several local worktrees and earlier objects. The exact source-to-object mapping and link recipe for that relink still need reconciliation before public binary publication. [Beta 11 binaries and corresponding source archive](https://github.com/dmorazasanchez/KytyPS5-Native-beta/releases/tag/2026.11.28-beta11) The MastaG reference package build-rule hash matches the upstream PKGBUILD template at the recorded packaging revision after resolving the commit, branch and package version. [MastaG package recipe](https://github.com/MastaG/bc250-emulators/blob/619879d6a58cfeb745812da66d81bb11f69bf5bc/packages/kytyps5-native-git/PKGBUILD.in) See the candidate build manifest for exact binary hashes.

[CachyOS Proton](https://github.com/CachyOS/proton-cachyos) supplied the legacy D3D12/DXGI bridge copies in the staging input. The verified official HelixSR ZIP and Proton runtime are user-supplied for the candidate. The selected Proton bridge files are discovered from that runtime. [Superkeka upstream](https://github.com/superkeka/KytyPS5-Native) · [MastaG upstream](https://github.com/MastaG/KytyPS5-Native) · [HelixSR](https://github.com/lonewolf0622/HelixSR)
