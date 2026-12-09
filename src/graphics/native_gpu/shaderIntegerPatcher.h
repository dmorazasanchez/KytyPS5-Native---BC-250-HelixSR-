// SPDX-License-Identifier: GPL-2.0-only
#ifndef EMULATOR_SRC_GRAPHICS_NATIVE_GPU_SHADERINTEGERPATCHER_H_
#define EMULATOR_SRC_GRAPHICS_NATIVE_GPU_SHADERINTEGERPATCHER_H_
#include "graphics/native_gpu/shaderPatcher.h"

namespace Libs::Graphics::NativeGpu {
// Lowers seven packed integer dot forms and GLOBAL addtid loads/stores to
// gfx1013 VALU and ordinary memory instructions. VOP3 readfirstlane maps
// directly to its native VOP1 spelling without scratch registers. Buffer/GLOBAL
// unsigned saturating subtraction atomics use native compare-and-swap retry loops.
// The original instruction positions and all non-targeted words are retained.
// Integer dots, addtid and subtraction atomics require four extra VGPRs;
// EXEC, VCC, SCC and original inputs are
// preserved. Refusals are transactional: no partially rewritten shader is returned.
// `kinds`: bit 0 the lowerings above, bit 1 (kNativePatchAtomicAlign) buffer atomics with an offset VGPR (offen): the
// stub clears the offset's low two bits in a private VGPR first. The BC-250 halts a wave on a buffer atomic whose
// address is not a multiple of four (tools/bc250-native-probe --danger atomic-align-1: no VM fault, the ring hangs),
// and PS5 titles issue them on byte buffers with the bit placed inside the dword by the same low bits.
inline constexpr uint32_t kNativePatchLowerings = 1, kNativePatchAtomicAlign = 2;
ShaderPatchResult PatchNativeIntegerInstructions(std::span<const uint32_t> code,
                                                 uint32_t                  num_vgprs,
                                                 uint32_t                  kinds = kNativePatchLowerings);
// True for a MUBUF atomic (not csub) with an offset VGPR, no LDS/TFE and an aligned immediate offset.
bool IsAlignableBufferAtomic(uint32_t w0, uint32_t w1);
} // namespace Libs::Graphics::NativeGpu
#endif
