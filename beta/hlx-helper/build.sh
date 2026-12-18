#!/usr/bin/env bash
# Builds hlx_server.exe(.so), the Winelib HLX helper, with the system's wineg++ (64-bit). The FidelityFX API headers
# come from deps/ffx-2.4.0 (MIT; api/include/vk/ffx_api_vk.h from 3rdparty/ffx-api). NVIDIA NGX SDK headers are
# proprietary and must be supplied separately. The D3D12 fallback is its own translation unit.
set -euo pipefail
cd "$(dirname "$0")"
H=deps/ffx-2.4.0
N=deps/nvngx_dlss_sdk
output=hlx_server.exe
opts=()
if [[ "${1:-}" == --fsr-only ]]; then
  # The standalone FSR helper has no NGX code or dependencies. Keep it
  # separate from the dual-backend package even for a local test build.
  opts+=(-DHLX_FSR_ONLY)
  output="${2:?use --fsr-only ABSOLUTE_OUTPUT_DIRECTORY}/hlx_server.exe"
  [[ "$output" == /* && "$output" != "$PWD/hlx_server.exe" ]] || exit 2
  mkdir -p -- "$(dirname "$output")"
elif [[ ! -f "$N/nvsdk_ngx.h" ]]; then
  echo "Supply NVIDIA NGX SDK headers under $N/ (separate vendor license required)." >&2
  exit 2
fi
wineg++ "${opts[@]}" -m64 -DWIDL_EXPLICIT_AGGREGATE_RETURNS -std=c++20 -O2 -I$H/upscalers/include -I$H/api/include -I$H/api/include/vk -I../../3rdparty/ffx-api/api/include/vk -Ideps/vulkan-headers -I$N \
  hlx_server.cpp hlx_d3d12_fallback.cpp -o "$output" -ld3d12 -ldxgi -luuid -ldl
echo "built $(sha256sum "$output.so" | cut -c1-16)"
