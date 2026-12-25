#version 450
// External overlay (KYTY_EXTERNAL_OVERLAY_SHM, externalOverlay.cpp): blends a 3840x2160 RGBA8 picture with
// premultiplied alpha, kept in a PS5 display buffer's tiled order, over the swapchain image. Drawn with a scissor
// per element that is showing, so only those pixels run this.

layout(location = 0) out vec4 color;

layout(std430, binding = 0) readonly buffer Picture {
	uint px[];
};

layout(push_constant) uniform Control {
	vec2 scale; // picture pixels per target pixel
	uint hdr;   // 1: HDR10 target
};

vec3 LinearToPq(vec3 normalized) {
	vec3 powered = pow(clamp(normalized, 0.0, 1.0), vec3(2610.0 / 16384.0));
	return pow((3424.0 / 4096.0 + (2413.0 / 128.0) * powered) /
	               (1.0 + (2392.0 / 128.0) * powered), vec3(2523.0 / 32.0));
}

vec3 SdrToHdr10(vec3 rgb) {
	rgb = clamp(rgb, 0.0, 1.0);
	vec3 linear = mix(rgb / 12.92, pow((rgb + 0.055) / 1.055, vec3(2.4)), greaterThan(rgb, vec3(0.04045)));
	// As gpu_video_out_overlay.frag: BT.709 to BT.2020, 250-nit reference white of 10,000 nits.
	const mat3 to_rec2020 = (250.0 / 10000.0) *
	    mat3(0.627404, 0.069097, 0.016391,
	         0.329283, 0.919540, 0.088013,
	         0.043313, 0.011362, 0.895595);
	return LinearToPq(to_rec2020 * linear);
}

// ExternalOverlayLayout::TiledOffset (externalOverlayLayout.h), in bytes.
uint TiledOffset(uint x, uint y) {
	uint o = ((x & 3u) << 2u) | ((y & 7u) << 4u) | (((x >> 2u) & 1u) << 7u) |
	         ((((x >> 3u) ^ (y >> 3u)) & 1u) << 8u) | ((((x >> 4u) ^ (y >> 4u)) & 1u) << 9u) |
	         ((((x >> 6u) ^ (y >> 5u)) & 1u) << 10u) | ((((x >> 5u) ^ (y >> 6u)) & 1u) << 11u) |
	         (((y >> 3u) & 1u) << 12u) | (((x >> 4u) & 1u) << 13u) | (((y >> 6u) & 1u) << 14u) |
	         (((x >> 6u) & 1u) << 15u);
	return (((y >> 7u) * 30u + (x >> 7u)) << 16u) | o;
}

vec4 Fetch(ivec2 p) {
	uvec2 c = uvec2(clamp(p, ivec2(0), ivec2(3839, 2159)));
	return unpackUnorm4x8(px[TiledOffset(c.x, c.y) >> 2u]); // R, G, B, A in byte order
}

void main() {
	vec4 c;
	if (scale == vec2(1.0)) {
		c = Fetch(ivec2(gl_FragCoord.xy));
	} else {
		// Bilinear over premultiplied pixels, at the target pixel's centre.
		vec2  s = gl_FragCoord.xy * scale - 0.5;
		ivec2 i = ivec2(floor(s));
		vec2  f = s - vec2(i);
		c = mix(mix(Fetch(i), Fetch(i + ivec2(1, 0)), f.x), mix(Fetch(i + ivec2(0, 1)), Fetch(i + ivec2(1, 1)), f.x), f.y);
	}
	if (hdr != 0u && c.a > 0.0) {
		c.rgb = SdrToHdr10(c.rgb / c.a) * c.a;
	}
	color = c;
}
