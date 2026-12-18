# KytyPS5 Native BC-250 0.1.0 build and packaging

The 0.1.0 package reuses the validated launcher assets and native code from the existing package. Its launcher is republished after the portability changes. Only the archive object is rebuilt for the fast and serial consolidated core relinks; the existing Beta 16 emulator objects and archive libraries are retained. The candidate package was assembled and tested on CachyOS BC-250.

A from-source build of the consolidated backend uses the release source, its Git submodules, and the dependency revisions pinned by CMake:

```bash
git submodule update --init --recursive
cmake -S . -B build-fast -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DKYTY_ZARCHIVE_LZ4=ON -DKYTY_ZARCHIVE_FAST=ON -DKYTY_PORTABLE_LIBM=ON
cmake --build build-fast --target kyty_emulator archive_file_tests
cmake -S . -B build-serial -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DKYTY_ZARCHIVE_LZ4=ON -DKYTY_ZARCHIVE_FAST=OFF -DKYTY_PORTABLE_LIBM=ON
cmake --build build-serial --target kyty_emulator archive_file_tests
dotnet publish beta/launcher/src/KytyPS5.Launcher/KytyPS5.Launcher.csproj \
  -c Release -r linux-x64 --self-contained false -o launcher-publish
```

Build dependencies include Clang or GCC, Ninja, Git, the .NET 10 SDK, the LZ4, Vulkan, XCB and other host development packages required by CMake. The HLX helper is built through `beta/hlx-helper/build.sh`, with the separately supplied vendor SDK headers specified there. The optional privileged GPU helper source is `tools/bc250-lodhw/kyty-lodhw.c`.

Starting with the validated Beta 16 GUI AppDir, overlay the updated launcher, packaging files and archive-enabled ELF variants. Use `beta/packaging/stage-beta16.sh` for the overlay and `beta/packaging/package-final.py` for the file checksums and distribution containers. The build manifest records each backend hash, and `check-native-abi.py` records per-ELF direct import versions, RPATH/RUNPATH and SONAME requirements. ELF imports give lower bounds. Startup was exercised against the host libraries listed in the validation report.

The incremental binaries do not have a verified bit-for-bit clean build. Before public distribution, the corresponding source review must cover the exact inherited compatibility backends, both reference executables and bundled third-party components. See [SOURCE-PROVENANCE.md](SOURCE-PROVENANCE.md).
