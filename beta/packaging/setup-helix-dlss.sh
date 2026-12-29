#!/usr/bin/env bash
# Build the user-owned HLX DLSS (Model E, Vulkan + DX12) network with the official unmodified HelixSR setup.
set -euo pipefail

bundle="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
py="$bundle/bin/python3"
[[ -x "$py" ]] || py="$(command -v python3)"
updater="$bundle/updater.py"

args=(update-helix --build-dlss)
zip_arg=""
has_consent=0
has_dlss_dll=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --consent-nvidia|--yes|-y) has_consent=1; args+=(--consent-nvidia) ;;
        --no-vulkan|--no-cache|--include-prereleases) args+=("$1") ;;
        --tag|--dlss-dll)
            [[ $# -ge 2 ]] || { echo "Missing value for $1" >&2; exit 2; }
            [[ "$1" == "--dlss-dll" ]] && has_dlss_dll=1
            args+=("$1" "$2"); shift ;;
        -h|--help)
            echo 'Usage: AppRun --setup-helix-dlss [HelixSR-X.Y.Z.zip] [--no-vulkan] [--no-cache] [--dlss-dll nvngx_dlss.dll] [--consent-nvidia]'
            exit 0 ;;
        -*) echo "Unknown option: $1" >&2; exit 2 ;;
        *) zip_arg="$1" ;;
    esac
    shift
done

if [[ -n "$zip_arg" ]]; then
    zip_real="$(realpath -e -- "$zip_arg")"
    args+=(--zip "$zip_real")
fi

if [[ $has_consent -eq 0 && $has_dlss_dll -eq 0 ]]; then
    if [[ ! -t 0 ]]; then
        echo 'Pass --consent-nvidia to confirm downloading NVIDIA DLSS 310.7.0 (https://github.com/NVIDIA/DLSS/blob/v310.7.0/LICENSE.txt), or --dlss-dll /path/to/nvngx_dlss.dll.' >&2
        exit 2
    fi
    echo 'HelixSR builds its local HLX DLSS (Model E) network on your PC from NVIDIA DLSS 310.7.0'
    echo '(https://github.com/NVIDIA/DLSS/blob/v310.7.0/LICENSE.txt) under the HelixSR Freeware License.'
    echo 'The resulting helixsr.dll stays strictly on this PC and must not be redistributed.'
    read -r -p 'Download official HelixSR/NVIDIA components and build HLX DLSS (Vulkan + DX12) now? [Y/n] ' reply || exit 2
    case "$reply" in ''|y|Y|yes|YES) args+=(--consent-nvidia) ;; *) echo 'Cancelled.'; exit 1 ;; esac
fi

exec "$py" -I "$updater" "${args[@]}"
