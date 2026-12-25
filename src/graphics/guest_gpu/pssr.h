#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_PSSR_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_PSSR_H_

#include "graphics/guest_gpu/gpu_defs.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <cstring>

namespace Libs::Graphics::Pssr {

enum Flags : uint32_t {
	kReverseDepth = 1u << 0, // depth 1 is near
	kAutoExposure = 1u << 1,
	kReset        = 1u << 2, // the history is discarded
	kSpatialOnly  = 1u << 3, // the inputs fit no temporal upscaler
};

// Zeroed depth, motion and exposure descriptors are absent inputs. Motion vectors times
// motion_scale are render-resolution pixels to the previous frame, y down, without jitter;
// jitter is how far the camera moved the picture in pixels, y down: the scene at p is drawn at p + jitter (the third column of the
// title's own projection says so: Picture::Adapters::Pssr::MatchProjection).
struct Request {
	uint32_t output[8];
	uint32_t input[8];
	uint32_t width;
	uint32_t height;
	uint32_t depth[8];
	uint32_t motion[8];
	uint32_t exposure[8];
	uint64_t context; // owner of the history
	uint32_t x;
	uint32_t y;
	float    jitter[2];
	float    motion_scale[2];
	float    pre_exposure;
	uint32_t flags;
};

constexpr uint32_t RequestDwords = sizeof(Request) / sizeof(uint32_t);
static_assert(sizeof(Request) == 208);

// ---- Packet version 2: the Request, then an Extension -----------------------------------------------------------
// The R_PSSR NOP carries the Request in its first RequestDwords body dwords (version 1). When the command space the
// title reserved holds it, the libraries append an Extension: every dispatch input and field the Request has no
// room for, exactly as the title passed it, and what the library found about each. A reader takes it only when the
// body is long enough and its magic and size match (ParsePacket), so a version 1 packet stays valid everywhere.
//
// The names follow libPsml.cpp's parameter structs. The offsets are what both of this tree's sources agree on (those
// structs' static asserts and tools/upscaler-scan's PSML_ABIS catalogue, checked against the stores in PPSA38500's and
// other titles' executables); what previous_depth, particle_mask/particle_bits, encoding, depth_range, motion_gamma,
// sharpness and color_space MEAN is not established by any vendor source available here. They are carried for
// diagnostics and for a later backend that can prove them; nothing forwards them to an upscaler today.
enum class Source : uint32_t { Unknown = 0, Psml = 1, PsmlLegacy = 2, Mfsr2 = 3 };

// What the title gave (a non-null descriptor, a field away from its neutral value).
enum Present : uint32_t {
	kHasPreviousDepth = 1u << 0,
	kHasParticleMask  = 1u << 1,
	kHasVrLookup      = 1u << 2,
	kHasMotionOffset  = 1u << 3,
	kHasMotionGamma   = 1u << 4, // neither 0 nor 1
	kHasDepthRange    = 1u << 5, // not (0, 0)
	kHasSharpness     = 1u << 6, // not 0
	kHasParticleBits  = 1u << 7,
	kHasEncoding      = 1u << 8, // not 0 (0 is linear)
	kHasColorSpace    = 1u << 9, // the context's color_space is known
};

// What the library found wrong with an input or field. A flagged optional input is kept in the packet as passed (for
// the diagnostics) but must not be used; a non-finite jitter, motion scale or pre-exposure also sets kSpatialOnly.
enum Issue : uint32_t {
	kDepthInvalid           = 1u << 0,  // present, but not a 2D image holding the render rectangle
	kMotionInvalid          = 1u << 1,
	kExposureInvalid        = 1u << 2,  // present, but not a 2D image
	kPreviousDepthInvalid   = 1u << 3,
	kParticleMaskInvalid    = 1u << 4,
	kInputAliasesOutput     = 1u << 5,  // an optional input's image starts where the output's does
	kNonFiniteJitter        = 1u << 6,
	kNonFiniteMotionScale   = 1u << 7,
	kNonFinitePreExposure   = 1u << 8,
	kNonFiniteDepthRange    = 1u << 9,
	kNonFiniteSharpness     = 1u << 10,
	kNonFiniteMotionOffset  = 1u << 11,
	kNonFiniteMotionGamma   = 1u << 12,
};

constexpr uint32_t ExtensionMagic = 0x32525350u; // "PSR2"
struct Extension {
	uint32_t magic;       // ExtensionMagic
	uint32_t dwords;      // ExtensionDwords
	uint32_t source;      // Source
	uint32_t title_flags; // the dispatch's flags word as the title passed it
	uint32_t present;     // Present
	uint32_t issues;      // Issue
	uint32_t previous_depth[8];
	uint32_t particle_mask[8];
	float    motion_offset[2];
	float    motion_gamma;
	float    depth_range[2];
	float    sharpness;
	uint32_t particle_bits;
	uint32_t encoding;
	uint32_t color_space;    // Mfsr2 context's color_space (Present::kHasColorSpace)
	uint32_t context_width;  // the context's output size
	uint32_t context_height;
	uint32_t context_generation; // Kyty-owned serial, distinguishes a reused mfsr2 context slot (0 in older v2 packets)
	uint32_t dispatch_id; // HLE sequence, distinct from the tracker id and video flip number
	uint32_t title_reset; // before the first-dispatch reset is added
	uint32_t reserved[4];
};
constexpr uint32_t ExtensionDwords = sizeof(Extension) / sizeof(uint32_t);
static_assert(sizeof(Extension) == 160);
// Body dwords of each version (the header dword comes before).
constexpr uint32_t PacketBodyV1 = RequestDwords;
constexpr uint32_t PacketBodyV2 = RequestDwords + ExtensionDwords;

// Reads a packet body of `dwords` dwords: false when it cannot hold a Request (the caller's error); *has_extension
// tells whether a well-formed Extension followed (else *extension is zeroed).
inline bool ParsePacket(const uint32_t* body, uint32_t dwords, Request* request, Extension* extension,
                        bool* has_extension) {
	*has_extension = false;
	std::memset(extension, 0, sizeof(*extension));
	if (body == nullptr || dwords < PacketBodyV1) {
		return false;
	}
	std::memcpy(request, body, sizeof(*request));
	if (dwords >= PacketBodyV2) {
		Extension e;
		std::memcpy(&e, body + RequestDwords, sizeof(e));
		if (e.magic == ExtensionMagic && e.dwords == ExtensionDwords) {
			*extension     = e;
			*has_extension = true;
		}
	}
	return true;
}

// The size a dispatch writes: the context's, or a smaller output texture of the same shape (Marvel's Wolverine asks a
// 3840x2160 context for 2560x1440 while it loads). Any other texture keeps the context's size, for the checks to refuse.
inline std::pair<uint32_t, uint32_t> OutputSize(uint32_t context_w, uint32_t context_h, uint32_t w, uint32_t h) {
	const bool smaller = w >= 960 && h >= 540 && w < context_w && h < context_h &&
	                     static_cast<uint64_t>(w) * context_h == static_cast<uint64_t>(h) * context_w;
	return smaller ? std::pair {w, h} : std::pair {context_w, context_h};
}

inline bool IsColorFormat(Prospero::BufferFormat format) {
	switch (format) {
		case Prospero::BufferFormat::k11_11_10Float:
		case Prospero::BufferFormat::k10_11_11Float:
		case Prospero::BufferFormat::k16_16_16_16Float: return true;
		default: return false;
	}
}

inline bool Finite2(const float (&v)[2]) {
	return std::isfinite(v[0]) && std::isfinite(v[1]);
}

} // namespace Libs::Graphics::Pssr

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_PSSR_H_
