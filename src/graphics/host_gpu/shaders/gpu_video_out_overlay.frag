#version 450
#extension GL_GOOGLE_include_directive : require

layout(location = 0) out vec4 color;

vec3 LinearToPq(vec3 normalized) {
	vec3 powered = pow(clamp(normalized, 0.0, 1.0), vec3(2610.0 / 16384.0));
	return pow((3424.0 / 4096.0 + (2413.0 / 128.0) * powered) /
	               (1.0 + (2392.0 / 128.0) * powered), vec3(2523.0 / 32.0));
}

vec3 SdrToHdr10(vec3 rgb, bool source_linear) {
	rgb = clamp(rgb, 0.0, 1.0);
	vec3 linear = source_linear ? rgb :
	    mix(rgb / 12.92, pow((rgb + 0.055) / 1.055, vec3(2.4)),
	        greaterThan(rgb, vec3(0.04045)));
	// Convert primaries and scale 250-nit reference white relative to 10,000 nits.
	const mat3 to_rec2020 = (250.0 / 10000.0) *
	    mat3(0.627404, 0.069097, 0.016391,
	         0.329283, 0.919540, 0.088013,
	         0.043313, 0.011362, 0.895595);
	return LinearToPq(to_rec2020 * linear);
}

#ifdef IMGUI_HDR
layout(set = 0, binding = 0) uniform texture2D image;
layout(set = 1, binding = 0) uniform sampler image_sampler;
layout(location = 0) in struct { vec4 Color; vec2 UV; } In;

void main() {
	vec4 sampled = In.Color * texture(sampler2D(image, image_sampler), In.UV);
	color = vec4(SdrToHdr10(sampled.rgb, false), sampled.a);
}
#else
#include "gpu_video_out_hdr10_to_sdr.inc"

layout(location = 0) in vec2 uv;
layout(binding = 0) uniform sampler2D source;
layout(binding = 1) uniform sampler2D pairedReal;

// FI stores X on the even checkerboard, Y on the odd. Gather order is
// bottom-left, bottom-right, top-right, top-left. Each diagonal must agree.
// At 3:2 the phases stay at least 1/6 texel from a footprint change.
vec3 reconstruct(vec3 base) {
	vec4 tags = textureGather(source, uv, 3);
	ivec2 cell = ivec2(floor(uv * vec2(2560, 1440) - 0.5));
	bool valid = max(tags.x, tags.y) < 224.5 / 255.0 && all(equal(tags.xy, tags.zw)) &&
	             all(greaterThanEqual(cell, ivec2(0))) && all(lessThan(cell, ivec2(2559, 1439)));
	vec2 pair = ((cell.x ^ cell.y) & 1) == 0 ? tags.yx : tags.xy;
	vec2 offset = (round(pair * 255.0) - 112.0) * 0.25;
	// Use screen coordinates for a strong UI footprint, never a scene vector.
	vec4 hud = vec4(equal(round(tags * 255.0), vec4(254.0)));
	bool ui = dot(hud, vec4(1.0)) >= 2.0 && all(lessThan(tags, vec4(254.5 / 255.0)));
	vec2 at = ui ? uv : uv + offset / vec2(3840, 2160);
	vec3 real = textureLod(pairedReal, at, 0.0).rgb;
	// Also reject UI at the reprojected location to avoid dragging it with the scene.
	vec4 dest = textureGather(source, at, 3);
	valid = valid && all(lessThan(dest, vec4(253.5 / 255.0)));
	vec3 diff = abs(real - base);
	float error = max(max(diff.r, diff.g), diff.b);
	// Use a convex blend only on resolved edges. Suppress large disagreement
	// (particles, missed UI, mismatched motion) and leave flat regions alone.
	vec3 grad = fwidth(base);
	float edge = max(max(grad.r, grad.g), grad.b);
	float weight = smoothstep(0.012, 0.10, edge) * (1.0 - smoothstep(0.15, 0.42, error));
	return ui ? real : mix(base, real, valid ? weight : 0.0);
}
layout(push_constant) uniform AlphaControl {
	uint flags; // bit 0: premultiplied, 1: HDR target, 2: PQ source, 3: linear source, 4: opaque, 5: paired FG
};

void main() {
	const uint HDR_TARGET = 2u;
	const uint PQ_SOURCE = 4u;
	vec4 sampled = texture(source, uv);
	if ((flags & 32u) != 0u) sampled.rgb = reconstruct(sampled.rgb);
	if ((flags & 16u) != 0u) {
		sampled.a = 1.0;
	}
	bool premultiplied = (flags & 1u) != 0u;
	bool source_linear = (flags & 8u) != 0u;
	uint conversion = flags & (HDR_TARGET | PQ_SOURCE);
	bool convert = conversion == HDR_TARGET || conversion == PQ_SOURCE || source_linear;
	if (convert && premultiplied) {
		sampled.rgb = sampled.a > 0.0 ? sampled.rgb / sampled.a : vec3(0.0);
	}
	if (conversion == HDR_TARGET) {
		sampled.rgb = SdrToHdr10(sampled.rgb, source_linear);
	} else if (conversion == PQ_SOURCE) {
		sampled.rgb = Hdr10ToSdr(sampled.rgb, source_linear);
	} else if (source_linear) {
		sampled.rgb = conversion == 0u ? LinearToSrgb(sampled.rgb)
		                               : LinearToPq(sampled.rgb * (1.0 / 10000.0));
	}
	if (!premultiplied || convert) {
		sampled.rgb *= sampled.a;
	}
	color = sampled;
}
#endif
