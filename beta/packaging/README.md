# KytyPS5 Native BC-250 0.1.0 packaging

The [user guide](../../README.md) covers installation and play on CachyOS BC-250. The [build guide](../../RELEASE-BUILD.md) describes the source build and the validated-AppDir overlay, while [source provenance](../../SOURCE-PROVENANCE.md) and [validation](../../VALIDATION.md) record the current evidence and publication status.

Use `stage-beta16.sh` with the validated input AppDir and the matching launcher and core binaries. Use `check-native-abi.py` to inventory the ELF requirements and `package-final.py` to generate file hashes and package containers. The [third-party inventory](THIRD-PARTY.md) lists the bundled runtime components and optional imports.
