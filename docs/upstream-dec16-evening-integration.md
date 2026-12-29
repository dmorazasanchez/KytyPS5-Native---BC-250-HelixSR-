# December 16 evening upstream integration
Fetched MastaG bc250 e52461738, Etisare dev 84e86e32c, Superkeka dev 923743287 (unchanged).
Base 919e84d18 (Astra FG tracker GO + merged EOP). Eight local commits through 80da670e4.
- 222e12fdf and cb68b0641: direct AvPlayer loop timestamp and guest abort improvements, compiled.
- 84e86e32c, faccf3e86: Decky flag catalog and tab navigation, source only.
- 72327da00, b9801e2ac, 2744a531e: title-specific defaults, preserve other titles.
- e52461738: default 2 already implemented, regional explicit 3 defaults removed and catalog updated. Private PSSR run retains explicit lookahead 3.
- 1180f870f: adapted to older native launcher systemd-run detach, source only.
- 45b85262: exact all-copy DCC learning already present.
- Earlier morning adaptations documented in previous merge notes; no duplicate apply.
Deferred: b714dab17 depends on newer automatic vblank configuration absent here (fixed-rate run unaffected); 65d1abcf7 requires missing status-shm infrastructure; b5547dc7c depends on newer installer (no automatic installation requested); d1678fbb5 Decky page conflicts; naming/readme-only changes not imported; aca0ed8ac trace-only conflicts with P0. WinMap default not changed because private run explicitly controls it.
Host incremental build of libC and avPlayer, linking matching Astra PSSR objects: SHA256 95fdfc3673c208835ebe7f660a4e78c84c59d8b0961a5f7a3fc0bab3cd1f61a0.
18 selector checks passed; 29 Decky Python tests, 28 passed and 1 skipped. JSON/shell syntax checks passed. TypeScript UI not built. No gameplay validation or public release.
Private package AppDir-evening-upstream, raw-evening-upstream.py play --fg fsr3. Dry run verified new ELF, both PSSR flags, 1440 FG and existing lookahead 3/U1=1. Original TAA and PSSR binaries preserved.
