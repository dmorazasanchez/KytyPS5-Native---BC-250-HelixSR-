// SPDX-License-Identifier: MIT
#pragma once
#include <ffx_upscale.h>
#include <cstdio>

inline uint32_t HlxDispatchFlags(uint32_t flags) {
	// Explicit SDR on both APIs. The wire continues to carry creation flags.
	return (flags & (FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE | FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE)) ==
	           FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE ? FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB : 0u;
}

inline void HlxTraceDispatch(uint64_t id, const ffxDispatchDescUpscale& d, uint32_t flags, unsigned status) {
	std::printf("HLX_FFX id=%llu status=%u create=%#x dispatch=%#x color=%d depth=%d motion=%d output=%d "
	            "reactive=%d exposure=%d jitter=%g,%g mv=%g,%g pre=%g reset=%d ms=%g near=%g far=%g fov=%g\n",
	            static_cast<unsigned long long>(id), status, flags, d.flags, !!d.color.resource, !!d.depth.resource,
	            !!d.motionVectors.resource, !!d.output.resource, !!d.reactive.resource, !!d.exposure.resource,
	            d.jitterOffset.x, d.jitterOffset.y, d.motionVectorScale.x, d.motionVectorScale.y, d.preExposure,
	            d.reset, d.frameTimeDelta, d.cameraNear, d.cameraFar, d.cameraFovAngleVertical);
}
