// This file is part of the FidelityFX SDK.
//
// Copyright (C) 2024 Advanced Micro Devices, Inc.
// 
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#if !defined(FFX_OPTICALFLOW_COMMON_H)
#define FFX_OPTICALFLOW_COMMON_H

#if defined(FFX_GPU)

#define SCD_OUTPUT_SCENE_CHANGE_SLOT            0
#define SCD_OUTPUT_HISTORY_BITS_SLOT            1
#define SCD_OUTPUT_COMPLETED_WORKGROUPS_SLOT    2


#define ffxClamp(x, a, b) (ffxMax(a, ffxMin(b, x)))


FfxUInt32 GetPackedLuma(FfxInt32 width, FfxInt32 x, FfxUInt32 luma0, FfxUInt32 luma1, FfxUInt32 luma2, FfxUInt32 luma3)
{
    FfxUInt32 packedLuma = luma0 | (luma1 << 8) | (luma2 << 16) | (luma3 << 24);

    if (x < 0)
    {
        FfxUInt32 outOfScreenFiller = packedLuma & 0xffu;
        if (x <= -1)
            packedLuma = (packedLuma << 8) | outOfScreenFiller;
        if (x <= -2)
            packedLuma = (packedLuma << 8) | outOfScreenFiller;
        if (x <= -3)
            packedLuma = (packedLuma << 8) | outOfScreenFiller;
    }
    else if (x > width - 4)
    {
        FfxUInt32 outOfScreenFiller = packedLuma & 0xff000000u;
        if (x >= width - 3)
            packedLuma = (packedLuma >> 8) | outOfScreenFiller;
        if (x >= width - 2)
            packedLuma = (packedLuma >> 8) | outOfScreenFiller;
        if (x >= width - 1)
            packedLuma = (packedLuma >> 8) | outOfScreenFiller;
    }
    return packedLuma;
}

FfxUInt32 Sad(FfxUInt32 a, FfxUInt32 b)
{
#if FFX_OPTICALFLOW_USE_MSAD4_INSTRUCTION == 1
    return msad4(a, FfxUInt32x2(b, 0), FfxUInt32x4(0, 0, 0, 0)).x;
#else
    // Kyty: canonical masked-SAD pattern matched by Mesa NIR's vkd3d_proton_msad -> nir_op_msad_4x8 -> RDNA2 v_msad_u8.
    // Reference bytes (b) are clamped to >= 1 in LoadOpticalFlowInput/PreviousInput (matching AMD's HLSL msad4 path).
    const FfxUInt32 r0 = (b >> 0u) & 0xffu,  s0 = (a >> 0u) & 0xffu;
    const FfxUInt32 r1 = (b >> 8u) & 0xffu,  s1 = (a >> 8u) & 0xffu;
    const FfxUInt32 r2 = (b >> 16u) & 0xffu, s2 = (a >> 16u) & 0xffu;
    const FfxUInt32 r3 = (b >> 24u) & 0xffu, s3 = (a >> 24u) & 0xffu;
    const FfxUInt32 m0 = (r0 == 0u) ? 0u : FfxUInt32(abs(FfxInt32(r0) - FfxInt32(s0)));
    const FfxUInt32 m1 = (r1 == 0u) ? 0u : FfxUInt32(abs(FfxInt32(r1) - FfxInt32(s1)));
    const FfxUInt32 m2 = (r2 == 0u) ? 0u : FfxUInt32(abs(FfxInt32(r2) - FfxInt32(s2)));
    const FfxUInt32 m3 = (r3 == 0u) ? 0u : FfxUInt32(abs(FfxInt32(r3) - FfxInt32(s3)));
    return (((m0 + m1) + m2) + m3);
#endif
}

FfxUInt32x4 QSad(FfxUInt32 a0, FfxUInt32 a1, FfxUInt32 b)
{
#if FFX_OPTICALFLOW_USE_MSAD4_INSTRUCTION == 1
    return msad4(b, FfxUInt32x2(a0, a1), FfxUInt32x4(0, 0, 0, 0));
#else
    FfxUInt32x4 sad;
    sad.x = Sad(a0, b);

    // Use addition (disjoint bit ranges, zero carry) so NIR keeps the shifted word intact
    // for vkd3d_proton_msad -> nir_op_msad_4x8 -> RDNA2 v_msad_u8 on all 4 alignments.
    const FfxUInt32 s1 = (a0 >> 8u)  + (a1 << 24u);
    const FfxUInt32 s2 = (a0 >> 16u) + (a1 << 16u);
    const FfxUInt32 s3 = (a0 >> 24u) + (a1 << 8u);
    sad.y = Sad(s1, b);
    sad.z = Sad(s2, b);
    sad.w = Sad(s3, b);
    return sad;
#endif
}

#endif  // #if defined(FFX_GPU)

#endif //!defined(FFX_OPTICALFLOW_COMMON_H)
