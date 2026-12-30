# Building 0.2.1

[← Project README](../README.md) · [Documentation index](../README.md#documentation)

## What the package is built from

| Part | Source |
| --- | --- |
| Main core (`kyty_emulator_native`, `kyty_emulator_gta_vi`) | this tag |
| TAA core (`kyty_emulator_taa`) | v0.1.9 plus two patches, see [`beta/packaging/taa-core`](../beta/packaging/taa-core/README.md); branch `release/v0.2.0-taa-core` |
| Launcher, scripts, title profiles, zswap lease client | this tag |
| Older cores, reference engines, helpers, bundled runtimes | unchanged from v0.1.9, listed in `BUILD-MANIFEST.json` |

## Build it

You need CMake, Ninja, Clang with lld, Rust (cargo, for the `.pkg` reader), .NET SDK 10, and the Vulkan, XCB and LZ4 development packages.

```bash
git clone https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-.git KytyPS5-Native
cd KytyPS5-Native && git checkout v0.2.1
git submodule update --init --recursive
export RUSTFLAGS="--remap-path-prefix=$HOME/.cargo=/cargo --remap-path-prefix=$PWD=."
map_flags="-ffile-prefix-map=$PWD=."
cmake -S . -B build -G Ninja "-DCMAKE_C_FLAGS=$map_flags" "-DCMAKE_CXX_FLAGS=$map_flags" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DKYTY_NATIVE_UPSCALER=ON -DKYTY_ZARCHIVE_FAST=ON -DKYTY_ZARCHIVE_LZ4=ON -DKYTY_PORTABLE_LIBM=ON \
  -DKYTY_STATIC_CXX_RUNTIME=ON -DKYTY_BUILD_LAUNCHER=OFF
cmake --build build --target kyty_emulator
make -C tools/bc250-zswap all
dotnet publish beta/launcher/src/KytyPS5.Launcher/KytyPS5.Launcher.csproj \
  -c Release -r linux-x64 --self-contained false -o launcher-publish
```

`KYTY_PORTABLE_LIBM` and `KYTY_STATIC_CXX_RUNTIME` keep the executable at glibc 2.38 without a libstdc++ requirement. Every test is its own target, for example `save_data_transaction_tests`. `native_gpu_hlx_packet_tests`, `native_gpu_mapping_sync_tests` and `native_gpu_mapping_index_tests` belong to the TAA core's command translator and build only there.

`beta/packaging/stage-release.py` puts the package together from the previous release's AppDir, both cores and the launcher. `beta/packaging/package-final.py` writes the TAR and the AppImage. `check-native-abi.py` and `check-package.py` check the result.

For a release with sources or build directories outside the checkout, add a prefix map for each external path. Set `KYTY_APPIMAGE_RUNTIME` to the same runtime file for staging and packaging. The staging script checks for local paths in rebuilt files.

The launcher uses .NET SDK 10. The optional HLX helper lives under `beta/hlx-helper` (building it requires separately supplied vendor SDK headers described by its build script), the GPU LOD helper under `tools/bc250-lodhw`, the optional per-game zswap shrinker helper/lease client under `tools/bc250-zswap`, the Decky plugin packager under `beta/packaging/package-decky-plugin.py`, and staging/verification tools under `beta/packaging`.

### Validation

See [VALIDATION-0.2.1.md](../VALIDATION-0.2.1.md).
