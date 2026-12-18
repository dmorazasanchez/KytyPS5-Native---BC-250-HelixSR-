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

#ifndef FFX_FRAMEINTERPOLATION_H
#define FFX_FRAMEINTERPOLATION_H

struct InterpolationSourceColor
{
    FfxFloat32x3 fRaw;
    FfxFloat32   fBilinearWeightSum;
};

InterpolationSourceColor NewInterpolationSourceColor()
{
    InterpolationSourceColor c;
    c.fRaw = FfxFloat32x3(0.0, 0.0, 0.0);
    c.fBilinearWeightSum = 0.0;
    return c;
}

InterpolationSourceColor SampleTextureBilinear(FfxBoolean isCurrent, FfxFloat32x2 fUv, FfxFloat32x2 fMotionVector, FfxInt32x2 texSize)
{
    InterpolationSourceColor result = NewInterpolationSourceColor();

    FfxFloat32x2 fReprojectedUv = fUv + fMotionVector;
    BilinearSamplingData bilinearInfo = GetBilinearSamplingData(fReprojectedUv, texSize);

    FfxFloat32x3 fColor = FfxFloat32x3(0.0, 0.0, 0.0);
    FfxFloat32 fWeightSum = 0.0f;
    for (FfxInt32 iSampleIndex = 0; iSampleIndex < 4; iSampleIndex++) {

        const FfxInt32x2 iOffset = bilinearInfo.iOffsets[iSampleIndex];
        const FfxInt32x2 iSamplePos = bilinearInfo.iBasePos + iOffset;

        // Kyty: issue the four independent fetches without divergent branches.
        // Invalid taps read a safe in-bounds texel, then select zero for both the
        // color and the weight: an HDR texel at (0,0) may be Inf/NaN, and NaN*0 is
        // NaN. Inside taps keep the original FP32 fma(c, w, sum) and the edge
        // renormalization (no sampler rounding).
        const FfxBoolean inside = IsInRect(iSamplePos, InterpolationRectBase(), InterpolationRectSize());
        const FfxInt32x2 pos = inside ? iSamplePos : FfxInt32x2(0, 0);
        const FfxFloat32 fWeight = inside ? bilinearInfo.fWeights[iSampleIndex] : 0.0f;
        FfxFloat32x3 fTap;
        if (isCurrent)
            fTap = LoadCurrentBackbuffer(pos).rgb;
        else
            fTap = LoadPreviousBackbuffer(pos).rgb;
        fColor += (inside ? fTap : FfxFloat32x3(0.0f, 0.0f, 0.0f)) * fWeight;
        fWeightSum += fWeight;
    }

    //normalize colors
    fColor = (fWeightSum != 0.0f) ? fColor / fWeightSum : FfxFloat32x3(0.0f, 0.0f, 0.0f);

    result.fRaw               = fColor;
    result.fBilinearWeightSum = fWeightSum;

    return result;
}

void updateInPaintingWeight(inout FfxFloat32 fInPaintingWeight, FfxFloat32 fFactor)
{
    fInPaintingWeight = ffxSaturate(ffxMax(fInPaintingWeight, fFactor));
}

void computeInterpolatedColor(FfxUInt32x2 iPxPos, out FfxFloat32x3 fInterpolatedColor, inout FfxFloat32 fInPaintingWeight, inout FfxFloat32 offsetCode)
{
    const FfxFloat32x2 fUvInInterpolationRect = (FfxFloat32x2(iPxPos - InterpolationRectBase()) + 0.5f) / InterpolationRectSize();
    const FfxFloat32x2 fUvInScreenSpace       = (FfxFloat32x2(iPxPos) + 0.5f) / DisplaySize();
    const FfxFloat32x2 fLrUvInInterpolationRect = fUvInInterpolationRect * (FfxFloat32x2(RenderSize()) / GetMaxRenderSize());

    const FfxFloat32x2 fUvLetterBoxScale = FfxFloat32x2(InterpolationRectSize()) / DisplaySize();

    // game MV are top left aligned, the function scales them to render res UV
    VectorFieldEntry gameMv;
    LoadInpaintedGameFieldMv(fUvInInterpolationRect, gameMv);

    // OF is done on the back buffers which already have black bars
    VectorFieldEntry ofMv;
    SampleOpticalFlowMotionVectorField(fUvInScreenSpace, ofMv);

    // Binarize disucclusion factor
    FfxFloat32x2 fDisocclusionFactor = FfxFloat32x2(FFX_EQUAL(ffxSaturate(SampleDisocclusionMask(fLrUvInInterpolationRect).xy), FfxFloat32x2(1.0, 1.0)));

    // kyty: the stored vectors are FSR's half vectors; at the generated frame's phase the source frames lie
    // KytyPrevScale() and KytyCurScale() of them away (both 1 at FSR's 0.5).
    InterpolationSourceColor fPrevColorGame = SampleTextureBilinear(false, fUvInScreenSpace, +gameMv.fMotionVector * KytyPrevScale() * fUvLetterBoxScale, DisplaySize()); // Get in previous frame buffer, the color of interpolated pixel
    InterpolationSourceColor fCurrColorGame = SampleTextureBilinear(true, fUvInScreenSpace, -gameMv.fMotionVector * KytyCurScale() * fUvLetterBoxScale, DisplaySize()); // Get color in current framebuffer, of color of interpolated pixel

    InterpolationSourceColor fPrevColorOF = SampleTextureBilinear(false, fUvInScreenSpace, +ofMv.fMotionVector * KytyPrevScale() * fUvLetterBoxScale, DisplaySize());
    InterpolationSourceColor fCurrColorOF = SampleTextureBilinear(true, fUvInScreenSpace, -ofMv.fMotionVector * KytyCurScale() * fUvLetterBoxScale, DisplaySize());

    FfxFloat32 fDisoccludedFactor = 0.0f;

    // Disocclusion logic
    {
        fDisocclusionFactor.x *= FfxFloat32(!gameMv.bPosOutside); // fDisocclusionFactor.x of 1 means the pos of interpolated pixel is within bounds of previous frame.
        fDisocclusionFactor.y *= FfxFloat32(!gameMv.bNegOutside); // fDisocclusionFactor.y of 1 means the pos of interpolated pixel is within bounds of current frame

        // Inpaint in bi-directional disocclusion areas
        updateInPaintingWeight(fInPaintingWeight, FfxFloat32(length(fDisocclusionFactor) <= FFX_FRAMEINTERPOLATION_EPSILON));

        // kyty: weight of the current frame at the phase (FSR: 0.5), pushed to one source where the other is occluded
        FfxFloat32 t = KytyPhase();
        t += (1.0f - KytyPhase()) * (1 - (fDisocclusionFactor.x));
        t -= KytyPhase() * (1 - (fDisocclusionFactor.y));
        // Say if fDisocclusionFactor.x is 1 and fDisocclusionFactor.y = 0, then t will be 0. fInterpolatedColor will be entirely from fPrevColorGame 
        fInterpolatedColor = ffxLerp(fPrevColorGame.fRaw, fCurrColorGame.fRaw, ffxSaturate(t));
        fDisoccludedFactor = ffxSaturate(1 - ffxMin(fDisocclusionFactor.x, fDisocclusionFactor.y));

        if (fPrevColorGame.fBilinearWeightSum == 0.0f)
        {
            fInterpolatedColor = fCurrColorGame.fRaw;
        }
        else if (fCurrColorGame.fBilinearWeightSum == 0.0f)
        {
            fInterpolatedColor = fPrevColorGame.fRaw;
        }
        if (fPrevColorGame.fBilinearWeightSum == 0 && fCurrColorGame.fBilinearWeightSum == 0)
        {
            fInPaintingWeight = 1.0f;
        }
    }

    {

        FfxFloat32 ofT = KytyPhase();

        if (fPrevColorOF.fBilinearWeightSum > 0 && fCurrColorOF.fBilinearWeightSum > 0)
        {
            ofT = KytyPhase();
        }
        else if (fPrevColorOF.fBilinearWeightSum > 0)
        {
            ofT = 0;
        } else {
            ofT = 1;
        }

        const FfxFloat32x3 ofColor = ffxLerp(fPrevColorOF.fRaw, fCurrColorOF.fRaw, ofT);

        FfxFloat32 fOF_Sim = NormalizedDot3(fPrevColorOF.fRaw, fCurrColorOF.fRaw);
        FfxFloat32 fGame_Sim = NormalizedDot3(fPrevColorGame.fRaw, fCurrColorGame.fRaw);

        fGame_Sim = ffxLerp(ffxMax(FFX_FRAMEINTERPOLATION_EPSILON, fGame_Sim), 1.0f, ffxSaturate(fDisoccludedFactor));
        FfxFloat32 fGameMvBias = ffxPow(ffxSaturate(fGame_Sim / ffxMax(FFX_FRAMEINTERPOLATION_EPSILON, fOF_Sim)), 1.0f);

        const FfxFloat32 fFrameIndexFactor = FfxFloat32(FrameIndexSinceLastReset() < 10);
        fGameMvBias = ffxLerp(fGameMvBias, 1.0f, fFrameIndexFactor);

        fInterpolatedColor = ffxLerp(ofColor, fInterpolatedColor, ffxSaturate(fGameMvBias));

        // Reuse FI's depth-tested bidirectional visibility, half motion and actual
        // source taps. Never extrapolate, clamp fast motion or follow an OF override.
        if (KytyReconstruct())
        {
            FfxFloat32x2 delta = -gameMv.fMotionVector * KytyCurScale() * FfxFloat32x2(InterpolationRectSize()) * 6.0f;
            FfxFloat32x3 err = abs(fPrevColorGame.fRaw - fCurrColorGame.fRaw);
            if (gameMv.bValid && gameMv.bPrimary && fDisoccludedFactor == 0.0f && fGameMvBias >= 0.95f &&
                ffxMax(abs(delta.x), abs(delta.y)) <= 112.0f &&
                ffxMax(ffxMax(err.x, err.y), err.z) < 0.16f)
            {
                // Two samples per component in every 2x2 footprint. The consumer
                // rejects the entire footprint if either diagonal disagrees.
                offsetCode = round(((iPxPos.x ^ iPxPos.y) & 1u) == 0u ? delta.x : delta.y) + 112.0f;
            }
        }

        // kyty: GetDebugBarColor() carries Kyty's fallback parameters (ffxFrameInterpolationDispatch): x >= 2 = the border.
        // Where a source position falls outside the screen FSR has one frame only, moved from elsewhere: a vignette drawn
        // over the picture becomes a visible frame in fast motion. There the current frame's own pixel, faded in over the
        // last part of the way to the border.
        // x + 4 = also the edge of something still on screen, + 8 = the steadier local mask (both below).
        FfxFloat32x3     fLocal        = GetDebugBarColor();
        const FfxBoolean bKytySteady = fLocal.x >= 8.0f;
        if (bKytySteady)
            fLocal.x -= 8.0f;
        const FfxBoolean bKytyOccluder = fLocal.x >= 4.0f;
        if (bKytyOccluder)
            fLocal.x -= 4.0f;
        const FfxBoolean bKytyEdge = fLocal.x >= 2.0f;
        if (bKytyEdge)
            fLocal.x -= 2.0f;
        if (bKytyEdge)
        {
            const FfxFloat32x2 fMvPx   = gameMv.fMotionVector * fUvLetterBoxScale * FfxFloat32x2(DisplaySize());
            const FfxFloat32x2 fA      = FfxFloat32x2(iPxPos) + fMvPx * KytyPrevScale();
            const FfxFloat32x2 fB      = FfxFloat32x2(iPxPos) - fMvPx * KytyCurScale();
            const FfxFloat32x2 fMin    = FfxFloat32x2(InterpolationRectBase());
            const FfxFloat32x2 fMax    = fMin + FfxFloat32x2(InterpolationRectSize()) - 1.0f;
            const FfxFloat32x2 fIn     = ffxMin(ffxMin(fA, fB) - fMin, fMax - ffxMax(fA, fB));
            const FfxFloat32   fInside = ffxMin(fIn.x, fIn.y); // < 0: a source is off screen
            const FfxFloat32   fPixelScale = FfxFloat32(DisplaySize().y) / 1080.0f;
            const FfxFloat32   fSoft   = ffxMax(fPixelScale, ffxMin(32.0f * fPixelScale, 0.25f * length(fMvPx)));
            const FfxFloat32   fEdge   = ffxSaturate(length(fMvPx) / fPixelScale - 0.5f) * (1.0f - ffxSaturate(fInside / fSoft));
            fInterpolatedColor         = ffxLerp(fInterpolatedColor, LoadCurrentBackbuffer(FfxInt32x2(iPxPos)), fEdge);
            fInPaintingWeight          = fInPaintingWeight * (1.0f - fEdge);
        }

        // kyty: the local fallback. x (less the flags) is its strength, y and z the mismatch where it starts and is
        // full. The two source colours along the vectors disagree, and the unmoved pixel agrees better: the content did not
        // move with its vector (a shadow that stays on screen over ground that moves): fade to the current frame there.
        const FfxFloat32x2 fLocalMv = gameMv.fMotionVector * fUvLetterBoxScale;
        const FfxFloat32 fMotion1080 = length(fLocalMv * FfxFloat32x2(DisplaySize())) * 1080.0f / FfxFloat32(DisplaySize().y);
        // Smooth subpixel activation in normalized 1080p units, rather than an abrupt resolution-dependent switch.
        const FfxFloat32 fMotionWeight = ffxSaturate((fMotion1080 - 0.25f) / 0.75f);
        if (fLocal.x > 0.0f && fPrevColorGame.fBilinearWeightSum > 0.0f && fCurrColorGame.fBilinearWeightSum > 0.0f
            && fMotionWeight > 0.0f)
        {
            // Nine taps around the pixel of both frames, in place and along the vectors. Their mean mismatch is a soft mask.
            // Their mean luminances find what it misses: inside a shadow that stays on screen while its ground moves, the
            // two sources can both be lit ground, agree, and leave a hole; but then they differ from the two frames'
            // agreeing luminance here. Tuned offline on this title's dumps against real middle frames.
            const FfxFloat32x3 fLumaW  = FfxFloat32x3(0.2126f, 0.7152f, 0.0722f);
            const FfxFloat32x2 fTap    = FfxFloat32x2(1.0f, 1.0f) * (FfxFloat32(DisplaySize().y) / 360.0f) / FfxFloat32x2(DisplaySize());
            const FfxFloat32x2 fToPrev = fLocalMv * KytyPrevScale();
            const FfxFloat32x2 fToCur  = -fLocalMv * KytyCurScale();
            FfxFloat32 fMask = 0.0f, fMaskMax = 0.0f, fMask2 = 0.0f, fMask3 = 0.0f, fP = 0.0f, fQ = 0.0f, fA = 0.0f, fB = 0.0f;
            FfxFloat32x3 fCeil = FfxFloat32x3(0.0f, 0.0f, 0.0f);
            for (FfxInt32 iY = -1; iY <= 1; iY++)
            {
                for (FfxInt32 iX = -1; iX <= 1; iX++)
                {
                    const FfxFloat32x2 fUvT = fUvInScreenSpace + FfxFloat32x2(iX, iY) * fTap;
                    const FfxFloat32x3 fPc  = SamplePreviousBackbuffer(fUvT);
                    const FfxFloat32x3 fQc  = SampleCurrentBackbuffer(fUvT);
                    const FfxFloat32   fPt  = dot(fPc, fLumaW);
                    const FfxFloat32   fQt  = dot(fQc, fLumaW);
                    const FfxFloat32   fAt  = dot(SamplePreviousBackbuffer(fUvT + fToPrev), fLumaW);
                    const FfxFloat32   fBt  = dot(SampleCurrentBackbuffer(fUvT + fToCur), fLumaW);
                    const FfxFloat32   fErr = abs(fAt - fBt) / (fBt + 0.05f);
                    const FfxFloat32   fSt  = abs(fPt - fQt) / (fQt + 0.05f);
                    const FfxFloat32   fM   = ffxSaturate((fErr - fLocal.y) / ffxMax(0.001f, fLocal.z - fLocal.y)) * ffxSaturate((fErr - fSt) / ffxMax(0.001f, fErr));
                    fMask += fM;
                    fMask3   = ffxMax(fMask3, ffxMin(fMask2, fM));
                    fMask2   = ffxMax(fMask2, ffxMin(fMaskMax, fM));
                    fMaskMax = ffxMax(fMaskMax, fM);
                    fCeil    = ffxMax(fCeil, ffxMax(fPc, fQc));
                    fP += fPt;
                    fQ += fQt;
                    fA += fAt;
                    fB += fBt;
                }
            }
            FfxFloat32 fMaskSum;
            // Half the mean, half the largest: the dragged copy of a shadow left its soft edge outside a mean mask (an
            // outline beside the shadow).
            fMaskSum = fMask * (1.0f / 18.0f) + fMaskMax * 0.5f;
            if (bKytySteady)
            {
                // Steadier from frame to frame: the third largest tap in place of the largest (one tap of fine detail, a
                // skyscraper's windows, no longer switches it), and only where the picture here stays the same.
                const FfxFloat32 fMean = fMask * (1.0f / 9.0f);
                const FfxFloat32 fSame = 1.0f - ffxSaturate((abs(fP - fQ) / (0.5f * (fP + fQ) + 0.45f) - 0.08f) / 0.17f);
                fMaskSum = fMean + 0.5f * ffxMax(0.0f, fMask3 - fMean) * fSame;
                // No pixel brighter than both frames around it (bright specks inside shadows).
                fInterpolatedColor = ffxLerp(fInterpolatedColor, ffxMin(fInterpolatedColor, fCeil), fLocal.x * fMotionWeight);
            }
            fMask = fMaskSum * (1.0f - ffxSaturate(fDisoccludedFactor));
            const FfxFloat32 fStill = (fP + fQ) * (1.0f / 18.0f);
            const FfxFloat32 fDiff  = abs((fA + fB) * (1.0f / 18.0f) - fStill) / (fStill + 0.05f);
            const FfxFloat32 fSelf  = abs(fP - fQ) * (1.0f / 9.0f) / (fStill + 0.05f);
            const FfxFloat32 fHole  = ffxSaturate((fDiff - 0.12f) / 0.23f) * ffxSaturate(3.0f * (0.4f * fDiff - fSelf) / ffxMax(0.001f, fDiff));
            fInterpolatedColor      = ffxLerp(fInterpolatedColor, LoadCurrentBackbuffer(FfxInt32x2(iPxPos)), fLocal.x * fMotionWeight * ffxMax(fMask, fHole));
        }
        if (bKytyOccluder)
        {
            // The edge of something that stays on screen in front of fast ground (the player on a motorbike): a source of the
            // ground's vector lands on it, where the field itself barely moves, and drags a copy of it. Five looks at the field
            // around each source; the current frame, softly, where they do.
            const FfxFloat32x2 fDisp = FfxFloat32x2(DisplaySize());
            const FfxFloat32x2 fFull = 2.0f * fLocalMv * fDisp * (1080.0f / fDisp.y); // whole frame's motion, 1080p pixels
            const FfxFloat32   fMag  = length(fFull);
            if (fMag > 8.0f)
            {
                const FfxFloat32x2 fStep = FfxFloat32x2(5.0f, 5.0f) * (fDisp.y / 1080.0f) / fDisp;
                FfxFloat32x2 fHit = FfxFloat32x2(0.0f, 0.0f);
                for (FfxInt32 iTap = 0; iTap < 5; iTap++)
                {
                    const FfxFloat32x2 fOff = iTap == 0 ? FfxFloat32x2(0.0f, 0.0f)
                        : (iTap < 3 ? FfxFloat32x2(iTap == 1 ? 1.0f : -1.0f, 0.0f) : FfxFloat32x2(0.0f, iTap == 3 ? 1.0f : -1.0f));
                    for (FfxInt32 iSide = 0; iSide < 2; iSide++)
                    {
                        const FfxFloat32x2 fMove = gameMv.fMotionVector * (iSide == 0 ? KytyPrevScale() : -KytyCurScale());
                        const FfxFloat32x2 fUvS  = clamp(fUvInInterpolationRect + fMove + fOff * fStep, FfxFloat32x2(0.0f, 0.0f), FfxFloat32x2(0.999f, 0.999f));
                        const FfxFloat32x2 fThereMv = LoadInpaintedGameFieldMvVec(fUvS);
                        const FfxFloat32x2 fThere = 2.0f * fThereMv * fUvLetterBoxScale * fDisp * (1080.0f / fDisp.y);
                        const FfxFloat32   fW     = ffxSaturate((length(fThere - fFull) - 0.35f * fMag) / (0.35f * fMag + 4.0f))
                                               * (1.0f - ffxSaturate((length(fThere) - 0.2f * fMag) / (0.2f * fMag + 1.0f)));
                        if (iSide == 0)
                            fHit.x += fW;
                        else
                            fHit.y += fW;
                    }
                }
                const FfxFloat32 fEdgeW = ffxSaturate(0.4f * ffxMax(fHit.x, fHit.y)) * ffxSaturate((fMag - 8.0f) / 16.0f);
                fInterpolatedColor = ffxLerp(fInterpolatedColor, LoadCurrentBackbuffer(FfxInt32x2(iPxPos)), fEdgeW);
                fInPaintingWeight  = fInPaintingWeight * (1.0f - fEdgeW);
            }
        }
    }
}

void computeFrameinterpolation(FfxInt32x2 iPxPos)
{
    FfxFloat32x3 fColor            = FfxFloat32x3(0, 0, 0);
    FfxFloat32   fInPaintingWeight = 0.0f;
    FfxFloat32   offsetCode = 225.0f;

    if (IsInRect(iPxPos, InterpolationRectBase(), InterpolationRectSize()) == false || FrameIndexSinceLastReset() == 0)
    {
        // if we just reset or we are out of the interpolation rect, copy the current back buffer and don't interpolate
        fColor = LoadCurrentBackbuffer(iPxPos);
    }
    else
    {
        computeInterpolatedColor(iPxPos, fColor, fInPaintingWeight, offsetCode);
    }

    if (KytyReconstruct())
        fInPaintingWeight = (fInPaintingWeight > 0.0f ? 225.0f + ffxMax(1.0f, 30.0f * fInPaintingWeight) : offsetCode) / 255.0f;
    StoreFrameinterpolationOutput(FfxInt32x2(iPxPos), FfxFloat32x4(fColor, fInPaintingWeight));
}

#endif  // FFX_FRAMEINTERPOLATION_H
