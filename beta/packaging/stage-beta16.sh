#!/usr/bin/env bash
# Stage a release candidate beside the validated input using already built binaries.
set -euo pipefail

if [[ $# != 6 ]]; then
    echo 'Usage: stage-beta16.sh VALIDATED_APPDIR OUTPUT_APPDIR LAUNCHER_PUBLISH FAST_ELF SERIAL_ELF GIT_COMMIT' >&2
    exit 2
fi
packaging="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd -- "$packaging/../.." && pwd)"
input="$(realpath -e -- "$1")"
app="$(realpath -m -- "$2")"
launcher="$(realpath -e -- "$3")"
fast="$(realpath -e -- "$4")"
serial="$(realpath -e -- "$5")"
commit="$(git -C "$repo" rev-parse --verify "$6^{commit}")"
[[ "$app" != "$input" && "$app/" != "$input/"* && ! -e "$app" ]]
test -x "$input/AppRun" -a -f "$launcher/KytyPS5.dll" -a -x "$fast" -a -x "$serial"

mkdir -p -- "$app"
rsync -a --exclude=/proton/ --exclude='/upscalers/HelixSR-*.zip' --exclude='/upscalers/helper/*.dll' \
    --exclude=/runtime/lib/libstdc++.so.6 --exclude=/runtime/lib/libgcc_s.so.1 --exclude=/FILES.sha256 \
    --exclude=/licenses/Proton-LICENSE --exclude=/licenses/Proton-OFL \
    --exclude=__pycache__/ "$input/" "$app/"
rsync -a --exclude='*.pdb' "$launcher/" "$app/launcher/"
for name in AppRun collect-report.py doctor.py import-upscalers.py prepare-runtime.py reference-runtime.py \
    runtime-implementation.py runtime-selector.sh runtime-settings.json selector-relocated.sh setup-helix-dlss.sh; do
    cp -a -- "$packaging/$name" "$app/$name"
done
cp -a -- "$packaging/tributes/." "$app/tributes"
cp -a -- "$packaging/"{THIRD-PARTY.md,LiberationSerif-OFL.txt} "$app/licenses/"
cp -a -- "$repo/"{README.md,RELEASE-BUILD.md,SOURCE-PROVENANCE.md,RELEASE-NOTES.md,VALIDATION.md} "$app/"
cp -a -- "$repo/tools/upscaler-scan/kyty_upscaler_scan/"{game.py,__main__.py} "$app/tools/upscaler-scan/kyty_upscaler_scan/"
install -m 755 "$fast" "$app/emulator/elf/kyty_emulator_native"
ln -f -- "$app/emulator/elf/kyty_emulator_native" "$app/emulator/elf/kyty_emulator_gta_vi"
install -m 755 "$serial" "$app/emulator/elf/kyty_emulator_archive_compat"
printf '%s\n' 0.1.0 > "$app/VERSION"
sed -i 's/^Name=.*/Name=KytyPS5 Native BC-250 0.1.0/' "$app/kytyps5.desktop"
cat > "$app/upscalers/HELIXSR.md" <<'MD'
# HelixSR 3.4.1

Import the official release archive and register the Proton Wine 11 files directory
with the commands in the main README. HelixSR's setup can create the optional DLSS
network locally. Missing optional runtime files leave the game-native path available.
MD
python3 - "$app" "$commit" <<'PY'
import hashlib
import json
from pathlib import Path
import sys

app = Path(sys.argv[1])
def digest(file):
    with file.open('rb') as binary:
        return hashlib.file_digest(binary, 'sha256').hexdigest()

manifest = app / 'BUILD-MANIFEST.json'
base = json.loads(manifest.read_text())
backends = {}
for path in sorted((app / 'emulator/elf').glob('kyty_emulator_*')):
    entry = dict(base.get('backends', {}).get(path.name, {}), sha256=digest(path))
    if path.name in ('kyty_emulator_native', 'kyty_emulator_gta_vi', 'kyty_emulator_archive_compat'):
        entry['origin'] = 'Beta 16 consolidated core with the updated archive object'
    backends[path.name] = entry
payload = {
    'version': '0.1.0',
    'display_name': 'KytyPS5 Native BC-250 0.1.0',
    'development_line': '2026.12.03-beta16',
    'status': 'release candidate',
    'source_commit': sys.argv[2],
    'upstream': base['upstream'],
    'build_method': 'Republished launcher and incremental archive object relink; other native backends inherited',
    'cpu_baseline': 'x86-64-v3',
    'minimum_core_glibc_import': '2.38',
    'minimum_complete_package_glibc_import': '2.44',
    'minimum_complete_package_glibcxx_import': '3.4.35',
    'minimum_complete_package_cxxabi_import': '1.3.13',
    'backends': backends,
    'launcher_sha256': digest(app / 'launcher/KytyPS5.dll'),
    'hlx_helper_sha256': digest(app / 'upscalers/helper/hlx_server.exe.so'),
    'lod_helper_sha256': digest(app / 'system/kyty-lodhw'),
    'optional_helixsr_zip': dict(base['helix_archive'], bundled=False),
    'default_profile': 'dmoraza',
    'first_run_graphics': {'resolution': '1920x1080', 'reconstruction': 'game', 'frame_generation': 'off'},
    'default_archive_reader': 'fast',
}
manifest.write_text(json.dumps(payload, indent=2) + '\n')
PY

chmod -R go-w,a+rX "$app"
