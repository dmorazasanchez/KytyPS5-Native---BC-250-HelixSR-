#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"/../../src/graphics/presentation/window
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
echo '#pragma once' >"$tmp/header"
for pass in Motion Cut; do
    flags=()
    if [[ $pass = Cut ]]; then flags=(-DCLASSIFY=1); fi
    glslangValidator -V --target-env vulkan1.2 -Os "${flags[@]}" fgNativeMotion.comp -o "$tmp/spv"
    spirv-val --target-env vulkan1.2 "$tmp/spv"
    echo "constexpr uint32_t kFgNative${pass}Spv[] = {" >>"$tmp/header"
    od -An -v -w32 -tx4 "$tmp/spv" | sed -E 's/ ([0-9a-f]+)/0x\1,/g;s/^/\t/' >>"$tmp/header"
    echo '};' >>"$tmp/header"
done
cp "$tmp/header" fgNativeMotion.spv.h
