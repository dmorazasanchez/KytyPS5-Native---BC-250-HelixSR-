# Building and validating 0.1.2

[← Project README](../README.md) · [Documentation index](../README.md#documentation)

## Build, source and validation

This release packages the `0.1.2` BC-250 development line (`dev/0.1.2-20261207`) and retains inherited compatibility/reference executables explicitly documented in `BUILD-MANIFEST.json` (never claiming inherited binaries were rebuilt). Rebuilt components in `0.1.2` are the consolidated fast (`KYTY_ZARCHIVE_FAST=ON`) and serial (`KYTY_ZARCHIVE_FAST=OFF`) emulator cores, the Avalonia `.NET 10` launcher, packaging/session/updater/doctor scripts, and the synchronized Decky plugin bundle (`0.1.2`).

To build the consolidated code from source, clone the repository, check out the release branch/tag, initialize Git submodules, install CMake/Ninja, Clang or GCC, Vulkan, XCB, LZ4 and other development dependencies, and run:

```bash
git clone https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-.git
cd KytyPS5-Native---BC-250-HelixSR-
git submodule update --init --recursive
cmake -S . -B build-fast -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DKYTY_ZARCHIVE_LZ4=ON -DKYTY_ZARCHIVE_FAST=ON -DKYTY_PORTABLE_LIBM=ON
cmake --build build-fast --target kyty_emulator archive_file_tests
cmake -S . -B build-serial -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DKYTY_ZARCHIVE_LZ4=ON -DKYTY_ZARCHIVE_FAST=OFF -DKYTY_PORTABLE_LIBM=ON
cmake --build build-serial --target kyty_emulator archive_file_tests
make -C tools/bc250-zswap all
dotnet publish beta/launcher/src/KytyPS5.Launcher/KytyPS5.Launcher.csproj \
  -c Release -r linux-x64 --no-self-contained -o launcher-publish
```

The launcher uses .NET SDK 10. The optional HLX helper lives under `beta/hlx-helper` (building it requires separately supplied vendor SDK headers described by its build script), the GPU LOD helper under `tools/bc250-lodhw`, the optional per-game zswap shrinker helper/lease client under `tools/bc250-zswap`, the Decky plugin packager under `beta/packaging/package-decky-plugin.py`, and staging/verification tools under `beta/packaging`.

### Validation summary

Full reproducible evidence — including exact hashes, ABI floor audit, automated C++/Python/Avalonia/UI checks, BC-250 sensor/clock audit, fresh XDG install, updater/rollback test, 500 MiB archive round-trip integrity, Demon's Souls controlled A/B, and matched steady-state live BC-250 gameplay windows (excluding loading) — is recorded in [VALIDATION-0.1.2.md](../VALIDATION-0.1.2.md).

**Known limitations & open provenance blockers:**
- Inherited compatibility binaries carried from `0.1.1` / Beta 16 (`ce11e334...`) and Beta 11 (`kyty_emulator_fast` family) do not yet have a verified source-to-object provenance mapping; they are clearly separated from rebuilt `0.1.2` binaries in `BUILD-MANIFEST.json` and `ELF-ABI.json`.
- Rebuilt consolidated cores stay within `GLIBC_2.38`, while the complete AppImage/TAR floor is `GLIBC_2.44 / GLIBCXX_3.4.35 / CXXABI_1.3.13` due to inherited compatibility/reference binaries and bundled runtime libraries.
- `/sys/module/zswap/parameters/shrinker_enabled` is a global kernel parameter requiring opt-in `--install-zswap-helper` for automatic per-game switching; multi-hour endurance sessions remain outside formal guarantees.
