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

#ifndef FFX_OPTICALFLOW_PREPARE_LUMA_H
#define FFX_OPTICALFLOW_PREPARE_LUMA_H

FfxFloat32 LuminanceToPerceivedLuminance(FfxFloat32 fLuminance)
{
    FfxFloat32 fPercievedLuminance = 0;
    if (fLuminance <= 216.0f / 24389.0f) {
        fPercievedLuminance = fLuminance * (24389.0f / 27.0f);
    }
    else {
        fPercievedLuminance = ffxPow(fLuminance, 1.0f / 3.0f) * 116.0f - 16.0f;
    }

    return fPercievedLuminance * 0.01f;
}

FfxFloat32 LinearLdrToLuminance(FfxFloat32x3 linearRec709RGB)
{
    FfxFloat32 fY = 0.2126 * linearRec709RGB.x + 0.7152 * linearRec709RGB.y + 0.0722 * linearRec709RGB.z;
    return fY;
}

FfxFloat32 LinearRec2020ToLuminance(FfxFloat32x3 linearRec2020RGB)
{
    FfxFloat32 fY = 0.2627 * linearRec2020RGB.x + 0.678 * linearRec2020RGB.y + 0.0593 * linearRec2020RGB.z;
    return fY;
}

FfxFloat32 PQCorrectedHdrToLuminance(FfxFloat32x3 pq, FfxFloat32 maxLuminance)
{
    FfxFloat32 fY = LinearRec2020ToLuminance(ffxLinearFromPQ(pq) * (10000.0f / maxLuminance));
    return fY;
}

FfxFloat32x3 ffxscRGBToLinear(FfxFloat32x3 value, FfxFloat32 minLuminance, FfxFloat32 maxLuminance)
{
    FfxFloat32x3 p = value - ffxBroadcast3(minLuminance / 80.0f);
    return p / ffxBroadcast3((maxLuminance - minLuminance) / 80.0f);
}

FfxFloat32 SCRGBCorrectedHdrToLuminance(FfxFloat32x3 scRGB, FfxFloat32 minLuminance, FfxFloat32 maxLuminance)
{
    FfxFloat32 fY = LinearLdrToLuminance(ffxscRGBToLinear(scRGB, minLuminance, maxLuminance));
    return fY;
}

void PrepareLuma(FfxInt32x2 iGlobalId, FfxInt32 iLocalIndex)
{
    // Kyty: batch all 4 bilinear color loads before a single transfer-function branch and 4 stores
    // so RDNA2 overlaps the 4 texture fetches in flight instead of serializing 4 vmcnt(0) stalls.
    const FfxInt32x2 base = iGlobalId * FfxInt32x2(2, 2);
    const FfxFloat32x3 c00 = LoadInputColor(base + FfxInt32x2(0, 0)).rgb;
    const FfxFloat32x3 c10 = LoadInputColor(base + FfxInt32x2(1, 0)).rgb;
    const FfxFloat32x3 c01 = LoadInputColor(base + FfxInt32x2(0, 1)).rgb;
    const FfxFloat32x3 c11 = LoadInputColor(base + FfxInt32x2(1, 1)).rgb;

    FfxFloat32 y00 = 0.0f, y10 = 0.0f, y01 = 0.0f, y11 = 0.0f;
    const FfxUInt32 backbufferTransferFunction = BackbufferTransferFunction();
    if (backbufferTransferFunction == 0)
    {
        y00 = LinearLdrToLuminance(c00);
        y10 = LinearLdrToLuminance(c10);
        y01 = LinearLdrToLuminance(c01);
        y11 = LinearLdrToLuminance(c11);
    }
    else if (backbufferTransferFunction == 1)
    {
        const FfxFloat32 maxLum = MinMaxLuminance()[1];
        y00 = LuminanceToPerceivedLuminance(PQCorrectedHdrToLuminance(c00, maxLum));
        y10 = LuminanceToPerceivedLuminance(PQCorrectedHdrToLuminance(c10, maxLum));
        y01 = LuminanceToPerceivedLuminance(PQCorrectedHdrToLuminance(c01, maxLum));
        y11 = LuminanceToPerceivedLuminance(PQCorrectedHdrToLuminance(c11, maxLum));
    }
    else if (backbufferTransferFunction == 2)
    {
        const FfxFloat32x2 mm = MinMaxLuminance();
        y00 = LuminanceToPerceivedLuminance(SCRGBCorrectedHdrToLuminance(c00, mm[0], mm[1]));
        y10 = LuminanceToPerceivedLuminance(SCRGBCorrectedHdrToLuminance(c10, mm[0], mm[1]));
        y01 = LuminanceToPerceivedLuminance(SCRGBCorrectedHdrToLuminance(c01, mm[0], mm[1]));
        y11 = LuminanceToPerceivedLuminance(SCRGBCorrectedHdrToLuminance(c11, mm[0], mm[1]));
    }

    StoreOpticalFlowInput(base + FfxInt32x2(0, 0), FfxUInt32(y00 * 255));
    StoreOpticalFlowInput(base + FfxInt32x2(1, 0), FfxUInt32(y10 * 255));
    StoreOpticalFlowInput(base + FfxInt32x2(0, 1), FfxUInt32(y01 * 255));
    StoreOpticalFlowInput(base + FfxInt32x2(1, 1), FfxUInt32(y11 * 255));
}

#endif // FFX_OPTICALFLOW_PREPARE_LUMA_H
