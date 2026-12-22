#include "graphics/guest_gpu/pm4.h"
#include "graphics/guest_gpu/pssr.h"
#include "graphics/shader/shaderBindings.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "loader/symbolDatabase.h"
#include "loader/systemContent.h"
#include "kernel/memory.h"
#include "loader/gtaPssr.h"

#include <cstdio>
#include <cstdlib>
#include <string>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace Libs::LibPsml {

LIB_VERSION("Psml", 1, "Psml", 1, 1);

namespace {

namespace Pm4  = Graphics::Pm4;
namespace Pssr = Graphics::Pssr;

constexpr int      NOT_INITIALIZED           = static_cast<int>(0x8a810001u);
constexpr int      ALREADY_INITIALIZED       = static_cast<int>(0x8a810002u);
constexpr int      TOO_MANY_CONTEXTS         = static_cast<int>(0x8a810004u);
constexpr int      INVALID_CONTEXT           = static_cast<int>(0x8a810005u);
constexpr int      COMMAND_BUFFER_FULL       = static_cast<int>(0x8a810006u);
constexpr int      COMMAND_BUFFER_BAD        = static_cast<int>(0x8a810007u);
constexpr int      INSUFFICIENT_BUFFER       = static_cast<int>(0x8a810008u);
constexpr int      ARGUMENT_NULL             = static_cast<int>(0x8a810009u);
constexpr int      TEXTURE_NULL              = static_cast<int>(0x8a81000au);
constexpr int      INVALID_TEXTURE           = static_cast<int>(0x8a81000bu);
constexpr int      INVALID_PARAMETER         = static_cast<int>(0x8a81000du);
constexpr int      UNSUPPORTED_RENDER_SIZE   = static_cast<int>(0x8a81000eu);
constexpr int      INVALID_OUTPUT_TEXTURE    = static_cast<int>(0x8a81000fu);
constexpr int      NOT_TRINITY_MODE          = static_cast<int>(0x8a810012u);
constexpr int      UNSUPPORTED_OUTPUT_SIZE   = static_cast<int>(0x8a810013u);
constexpr int      INVALID_SHARED_RESOURCES  = static_cast<int>(0x8a810014u);
constexpr int      TOO_MANY_SHARED_RESOURCES = static_cast<int>(0x8a810015u);
constexpr uint64_t MEMORY_BLOCK_SIZE         = 0x200000;
// The R_PSSR packet: header and Request (version 1), and the Extension when the space holds it (version 2, pssr.h).
constexpr uint32_t PACKET_DWORDS             = 1 + Pssr::PacketBodyV1;
constexpr uint32_t PACKET_DWORDS_V2          = 1 + Pssr::PacketBodyV2;

struct MemoryRequirements {
	uint64_t block_size;
	uint64_t alignment;
	uint64_t block_count;
};

struct DirectMemoryBlock {
	uint64_t offset;
	uint64_t size;
};

struct MemoryParameters {
	uint32_t                 profile;
	uint32_t                 flags;
	const DirectMemoryBlock* blocks;
	uint64_t                 block_count;
};

struct SharedParameters {
	MemoryParameters memory;
	uint64_t         virtual_address;
};

struct ContextParameters {
	MemoryParameters memory;
	uint16_t         width;
	uint16_t         height;
	uint32_t         reserved;
	const void*      depth_copy;
	const void*      motion_copy;
	const char*      name;
	void*            shared;
};
static_assert(offsetof(ContextParameters, width) == 0x18);
static_assert(offsetof(ContextParameters, shared) == 0x38);

struct DispatchParameters {
	const uint32_t* output;
	const uint32_t* color;
	const uint32_t* motion;
	const uint32_t* previous_depth;
	const uint32_t* depth;
	const uint32_t* exposure;
	uint8_t         unused0[0x34];
	float           pre_exposure;
	uint8_t         unused1[0x88];
	uint32_t        width;
	uint32_t        height;
	uint32_t        x;
	uint32_t        y;
	float           jitter[2];
	float           motion_scale[2];
	float           motion_offset[2];
	float           motion_gamma;
	uint8_t         reset;
	uint32_t        flags;
	const void*     vr_lookup;
};
static_assert(offsetof(DispatchParameters, pre_exposure) == 0x64);
static_assert(offsetof(DispatchParameters, width) == 0xf0);
static_assert(offsetof(DispatchParameters, vr_lookup) == 0x128);

// The older layout: no render offset or VR lookup, and only two flags.
struct LegacyDispatchParameters {
	uint8_t  render[offsetof(DispatchParameters, x)];
	uint8_t  motion[offsetof(DispatchParameters, flags) - offsetof(DispatchParameters, jitter)];
	uint32_t flags;
};
static_assert(offsetof(LegacyDispatchParameters, flags) == 0x118);

constexpr uint32_t VIEW_DEPTH    = 1u << 14;
constexpr uint32_t REVERSE_DEPTH = 1u << 15;
constexpr uint32_t PASS_THROUGH  = 1u << 31;

struct SharedResources {
	uint32_t contexts = 0;
};

struct Context {
	uint32_t         width;
	uint32_t         height;
	SharedResources* shared;
};

struct CommandSpace {
	uint32_t* cmd;
	uint32_t  dwords;
};

std::mutex                                                g_mutex;
bool                                                      g_initialized = false;
std::unique_ptr<SharedResources>                          g_shared;
std::unordered_map<const void*, std::unique_ptr<Context>> g_contexts;

uint64_t SharedBlockCount(uint32_t profile) {
	constexpr uint64_t bytes[] = {0x06200000, 0x18200000, 0x12200000};
	return profile < 3 ? (bytes[profile] + 0x600000) / MEMORY_BLOCK_SIZE : 0;
}

int CheckContext(const void* context) {
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	return g_contexts.contains(context) ? OK : INVALID_CONTEXT;
}

void CopyDescriptor(uint32_t (&out)[8], const uint32_t* descriptor) {
	if (descriptor != nullptr) {
		std::memcpy(out, descriptor, sizeof(out));
	}
}

Graphics::ShaderTextureResource Descriptor(const uint32_t (&words)[8]) {
	Graphics::ShaderTextureResource t;
	std::memcpy(t.fields, words, sizeof(t.fields));
	return t;
}

bool IsNull(const uint32_t (&words)[8]) {
	return Descriptor(words).IsNull();
}

// A present optional input that may be used: a 2D image (any tiling, depth included) whose selected level holds
// the render rectangle (`rect` false: any size, e.g. a 1x1 exposure).
bool Usable(const uint32_t (&words)[8], const Pssr::Request& request, bool rect) {
	namespace Gpu = Graphics::Prospero;
	const auto t  = Descriptor(words);
	if (t.IsNull() || (t.Type() != Gpu::ImageType::kColor2D && t.Type() != Gpu::ImageType::kColor2DArray) ||
	    t.BaseLevel() > t.LastLevel()) {
		return false;
	}
	const uint64_t width  = std::max(1u, (t.Width5() + 1u) >> t.BaseLevel());
	const uint64_t height = std::max(1u, (t.Height5() + 1u) >> t.BaseLevel());
	return !rect || (uint64_t {request.x} + request.width <= width && uint64_t {request.y} + request.height <= height);
}

// What both libraries record about the inputs the Request carries, and about each optional one, into `ext`
// (whose descriptors are filled). Returns the flags with kSpatialOnly added for a non-finite jitter or motion scale.
uint32_t CheckInputs(const Pssr::Request& request, Pssr::Extension& ext, uint32_t flags) {
	const uint64_t output = Descriptor(request.output).Base40();
	const auto     note   = [&](const uint32_t (&words)[8], bool rect, uint32_t invalid, uint32_t present) {
		if (IsNull(words)) {
			return;
		}
		ext.present |= present;
		if (!Usable(words, request, rect)) {
			ext.issues |= invalid;
		}
		if (Descriptor(words).Base40() == output) {
			ext.issues |= Pssr::kInputAliasesOutput | invalid;
		}
	};
	note(request.depth, true, Pssr::kDepthInvalid, 0);
	note(request.motion, true, Pssr::kMotionInvalid, 0);
	note(request.exposure, false, Pssr::kExposureInvalid, 0);
	note(ext.previous_depth, true, Pssr::kPreviousDepthInvalid, Pssr::kHasPreviousDepth);
	note(ext.particle_mask, true, Pssr::kParticleMaskInvalid, Pssr::kHasParticleMask);
	if (!Pssr::Finite2(request.jitter)) {
		ext.issues |= Pssr::kNonFiniteJitter;
		flags |= Pssr::kSpatialOnly;
	}
	if (!Pssr::Finite2(request.motion_scale)) {
		ext.issues |= Pssr::kNonFiniteMotionScale;
		flags |= Pssr::kSpatialOnly;
	}
	if (!Pssr::Finite2(ext.motion_offset)) {
		ext.issues |= Pssr::kNonFiniteMotionOffset;
	}
	if (ext.motion_offset[0] != 0.0f || ext.motion_offset[1] != 0.0f) {
		ext.present |= Pssr::kHasMotionOffset;
	}
	return flags;
}

// Both dispatch parameter structs name their common fields alike.
template <typename Parameters>
Pssr::Request MakeRequest(const void* context, const Parameters& params, uint32_t flags,
                          float pre_exposure) {
	Pssr::Request request {.width        = params.width,
	                       .height       = params.height,
	                       .context      = reinterpret_cast<uintptr_t>(context),
	                       .x            = params.x,
	                       .y            = params.y,
	                       .jitter       = {params.jitter[0], params.jitter[1]},
	                       .motion_scale = {params.motion_scale[0], params.motion_scale[1]},
	                       .pre_exposure = pre_exposure};
	CopyDescriptor(request.output, params.output);
	CopyDescriptor(request.input, params.color);
	CopyDescriptor(request.depth, params.depth);
	CopyDescriptor(request.motion, params.motion);
	CopyDescriptor(request.exposure, params.exposure);
	if (params.reset != 0) {
		flags |= Pssr::kReset;
	}
	if (params.motion_offset[0] != 0.0f || params.motion_offset[1] != 0.0f) {
		flags |= Pssr::kSpatialOnly;
	}
	request.flags = flags;
	return request;
}

// Version 2 when the space holds the Extension, else version 1 (a caller that reserved the older packet size).
void WritePacket(const CommandSpace& space, const Pssr::Request& request, const Pssr::Extension& ext) {
	space.cmd[0] = KYTY_PM4(space.dwords, Pm4::IT_NOP, Pm4::R_PSSR);
	std::memcpy(space.cmd + 1, &request, sizeof(request));
	uint32_t used = PACKET_DWORDS;
	if (space.dwords >= PACKET_DWORDS_V2) {
		std::memcpy(space.cmd + PACKET_DWORDS, &ext, sizeof(ext));
		used = PACKET_DWORDS_V2;
	}
	std::memset(space.cmd + used, 0, (space.dwords - used) * sizeof(uint32_t));
}

Pssr::Extension NewExtension(Pssr::Source source, uint32_t title_flags, uint32_t width, uint32_t height) {
	Pssr::Extension ext {};
	ext.magic          = Pssr::ExtensionMagic;
	ext.dwords         = Pssr::ExtensionDwords;
	ext.source         = static_cast<uint32_t>(source);
	ext.title_flags    = title_flags;
	ext.context_width  = width;
	ext.context_height = height;
	return ext;
}

int KYTY_SYSV_ABI Initialize() {
	std::lock_guard lock(g_mutex);
	if (!Loader::SystemContentIsTrinityMode()) {
		return NOT_TRINITY_MODE;
	}
	if (g_initialized) {
		return ALREADY_INITIALIZED;
	}
	g_initialized = true;
	return OK;
}

int KYTY_SYSV_ABI GetSharedRequirements(MemoryRequirements* out, const MemoryParameters* params) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (out == nullptr || params == nullptr) {
		return ARGUMENT_NULL;
	}
	const auto blocks = SharedBlockCount(params->profile);
	if (blocks == 0) {
		return INVALID_PARAMETER;
	}
	*out = {MEMORY_BLOCK_SIZE, MEMORY_BLOCK_SIZE, blocks};
	return OK;
}

int KYTY_SYSV_ABI CreateSharedResources(void** out, const SharedParameters* params) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (out == nullptr || params == nullptr || params->memory.blocks == nullptr) {
		return ARGUMENT_NULL;
	}
	const auto required = SharedBlockCount(params->memory.profile);
	if (required == 0 || params->memory.flags != 0) {
		return INVALID_PARAMETER;
	}
	if (params->memory.block_count < required) {
		return INSUFFICIENT_BUFFER;
	}
	if (g_shared) {
		return TOO_MANY_SHARED_RESOURCES;
	}
	g_shared = std::make_unique<SharedResources>();
	*out     = g_shared.get();
	return OK;
}

int KYTY_SYSV_ABI ReleaseSharedResources(void* resources) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (!g_shared || resources != g_shared.get()) {
		return INVALID_SHARED_RESOURCES;
	}
	if (g_shared->contexts != 0) {
		return INVALID_CONTEXT;
	}
	g_shared.reset();
	return OK;
}

int KYTY_SYSV_ABI GetContextRequirements(MemoryRequirements* out, const void* params) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (out == nullptr || params == nullptr) {
		return ARGUMENT_NULL;
	}
	*out = {MEMORY_BLOCK_SIZE, MEMORY_BLOCK_SIZE, 1};
	return OK;
}

int CreateContext(void** out, const MemoryParameters* memory, uint32_t width, uint32_t height,
                  void* shared, bool use_shared) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (out == nullptr || memory == nullptr || memory->blocks == nullptr) {
		return ARGUMENT_NULL;
	}
	if (memory->profile > 2) {
		return INVALID_PARAMETER;
	}
	if (memory->block_count == 0) {
		return INSUFFICIENT_BUFFER;
	}
	if (width == 0 || height == 0 || width > 16384 || height > 16384) {
		return UNSUPPORTED_OUTPUT_SIZE;
	}
	if (use_shared && (!g_shared || shared != g_shared.get())) {
		return INVALID_SHARED_RESOURCES;
	}
	if (g_contexts.size() == 4) {
		return TOO_MANY_CONTEXTS;
	}
	auto record =
	    std::make_unique<Context>(Context {width, height, use_shared ? g_shared.get() : nullptr});
	auto* handle = record.get();
	g_contexts.emplace(handle, std::move(record));
	if (handle->shared != nullptr) {
		++handle->shared->contexts;
	}
	*out = handle;
	return OK;
}

int KYTY_SYSV_ABI CreateFixedContext(void** out, const MemoryParameters* params) {
	const bool large = params != nullptr && params->profile == 1;
	return CreateContext(out, params, large ? 7680 : 3840, large ? 4320 : 2160, nullptr, false);
}

int KYTY_SYSV_ABI CreatePrivateContext(void** out, const ContextParameters* params) {
	return CreateContext(out, params == nullptr ? nullptr : &params->memory,
	                     params == nullptr ? 0 : params->width,
	                     params == nullptr ? 0 : params->height, nullptr, false);
}

int KYTY_SYSV_ABI CreateSharedContext(void** out, const ContextParameters* params) {
	return CreateContext(
	    out, params == nullptr ? nullptr : &params->memory, params == nullptr ? 0 : params->width,
	    params == nullptr ? 0 : params->height, params == nullptr ? nullptr : params->shared, true);
}

int KYTY_SYSV_ABI ReleaseContext(void* context) {
	std::lock_guard lock(g_mutex);
	if (const int error = CheckContext(context); error != OK) {
		return error;
	}
	auto& record = g_contexts.at(context);
	if (record->shared != nullptr) {
		--record->shared->contexts;
	}
	g_contexts.erase(context);
	return OK;
}

int KYTY_SYSV_ABI GetPacketSize(const void* context, uint32_t* out_size) {
	std::lock_guard lock(g_mutex);
	if (const int error = CheckContext(context); error != OK) {
		return error;
	}
	if (out_size == nullptr) {
		return ARGUMENT_NULL;
	}
	*out_size = PACKET_DWORDS_V2;
	return OK;
}

int DispatchFrom(Pssr::Source source, const void* context, const CommandSpace* space,
                 const DispatchParameters* params) {
	std::lock_guard lock(g_mutex);
	if (const int error = CheckContext(context); error != OK) {
		return error;
	}
	if (space == nullptr || params == nullptr || space->cmd == nullptr) {
		return ARGUMENT_NULL;
	}
	if (space->dwords < PACKET_DWORDS) {
		return COMMAND_BUFFER_FULL;
	}
	if (space->dwords > 0x4001) {
		return COMMAND_BUFFER_BAD;
	}
	if (params->output == nullptr || params->color == nullptr) {
		return TEXTURE_NULL;
	}
	Graphics::ShaderTextureResource input, output;
	std::memcpy(input.fields, params->color, sizeof(input.fields));
	std::memcpy(output.fields, params->output, sizeof(output.fields));
	namespace Gpu    = Graphics::Prospero;
	const auto is_2d = [](const Graphics::ShaderTextureResource& descriptor) {
		return !descriptor.IsNull() &&
		       (descriptor.Type() == Gpu::ImageType::kColor2D ||
		        descriptor.Type() == Gpu::ImageType::kColor2DArray) &&
		       descriptor.TileMode() != Gpu::TileMode::kDepth &&
		       descriptor.BaseLevel() <= descriptor.LastLevel() &&
		       descriptor.LastLevel() <= descriptor.MaxMip() &&
		       descriptor.BaseArray5() <= descriptor.Depth();
	};
	if (!is_2d(input) || !Pssr::IsColorFormat(input.Format())) {
		return INVALID_TEXTURE;
	}
	if (!is_2d(output) || output.Format() != Gpu::BufferFormat::k11_11_10Float ||
	    output.TileMode() != Gpu::TileMode::kStandard256B || output.BaseLevel() != 0 ||
	    output.LastLevel() != 0 || output.MaxMip() != 0 || output.BaseArray5() != 0 ||
	    output.Depth() != 0 || input.Base40() == output.Base40()) {
		return INVALID_OUTPUT_TEXTURE;
	}
	const uint32_t input_width  = std::max(1u, (input.Width5() + 1u) >> input.BaseLevel());
	const uint32_t input_height = std::max(1u, (input.Height5() + 1u) >> input.BaseLevel());
	if (params->width == 0 || params->height == 0 || params->width > input_width ||
	    params->height > input_height) {
		return UNSUPPORTED_RENDER_SIZE;
	}
	const auto& record = *g_contexts.at(context);
	if (uint32_t(output.Width5()) + 1 != record.width ||
	    uint32_t(output.Height5()) + 1 != record.height) {
		return INVALID_OUTPUT_TEXTURE;
	}
	// Reverse depth and auto exposure are bits 15 and 16.
	uint32_t flags = (params->flags >> 15) & (Pssr::kReverseDepth | Pssr::kAutoExposure);
	if ((params->flags & (VIEW_DEPTH | PASS_THROUGH)) != 0 || params->vr_lookup != nullptr ||
	    (params->motion_gamma != 0.0f && params->motion_gamma != 1.0f)) {
		flags |= Pssr::kSpatialOnly;
	}
	auto ext = NewExtension(source, params->flags, record.width, record.height);
	CopyDescriptor(ext.previous_depth, params->previous_depth);
	ext.motion_offset[0] = params->motion_offset[0];
	ext.motion_offset[1] = params->motion_offset[1];
	ext.motion_gamma     = params->motion_gamma;
	if (params->vr_lookup != nullptr) {
		ext.present |= Pssr::kHasVrLookup;
	}
	if (params->motion_gamma != 0.0f && params->motion_gamma != 1.0f) {
		ext.present |= Pssr::kHasMotionGamma;
	}
	if (!std::isfinite(params->motion_gamma)) {
		ext.issues |= Pssr::kNonFiniteMotionGamma;
	}
	float pre_exposure = params->pre_exposure == 0.0f ? 1.0f : params->pre_exposure;
	if (!std::isfinite(pre_exposure)) {
		// (it scales the history: a temporal upscaler cannot take it; the spatial path ignores it)
		ext.issues |= Pssr::kNonFinitePreExposure;
		flags |= Pssr::kSpatialOnly;
		pre_exposure = 1.0f;
	}
	auto request  = MakeRequest(context, *params, flags, pre_exposure);
	request.flags = CheckInputs(request, ext, request.flags);
	WritePacket(*space, request, ext);
	return OK;
}

int KYTY_SYSV_ABI Dispatch(const void* context, const CommandSpace* space,
                           const DispatchParameters* params) {
	return DispatchFrom(Pssr::Source::Psml, context, space, params);
}

int KYTY_SYSV_ABI LegacyDispatch(const void* context, const CommandSpace* space,
                                 const LegacyDispatchParameters* legacy) {
	if (legacy == nullptr) {
		return DispatchFrom(Pssr::Source::PsmlLegacy, context, space, nullptr);
	}
	DispatchParameters params {};
	auto*              bytes = reinterpret_cast<uint8_t*>(&params);
	std::memcpy(bytes, legacy->render, sizeof(legacy->render));
	std::memcpy(bytes + offsetof(DispatchParameters, jitter), legacy->motion,
	            sizeof(legacy->motion));
	params.flags = legacy->flags & (REVERSE_DEPTH | PASS_THROUGH);
	return DispatchFrom(Pssr::Source::PsmlLegacy, context, space, &params);
}

int KYTY_SYSV_ABI GetMipmapBias(const void* context, float* bias, uint32_t width, uint32_t height) {
	std::lock_guard lock(g_mutex);
	if (const int error = CheckContext(context); error != OK) {
		return error;
	}
	if (bias == nullptr) {
		return ARGUMENT_NULL;
	}
	if (width == 0 || height == 0) {
		return UNSUPPORTED_RENDER_SIZE;
	}
	*bias = std::log2(float(width) / float(g_contexts.at(context)->width)) - 1.0f;
	return OK;
}

int KYTY_SYSV_ABI ValidateContext(const void* context) {
	std::lock_guard lock(g_mutex);
	return CheckContext(context);
}

} // namespace

namespace Mfsr2 {

LIB_VERSION("Psml_mfsr2", 1, "Psml", 1, 1);

namespace {

constexpr int      NOT_INITIALIZED           = static_cast<int>(0x8a8a0001u);
constexpr int      ALREADY_INITIALIZED       = static_cast<int>(0x8a8a0002u);
constexpr int      INVALID_PROFILE           = static_cast<int>(0x8a8a0003u);
constexpr int      INVALID_CONTEXT           = static_cast<int>(0x8a8a0005u);
constexpr int      COMMAND_BUFFER_CORRUPTED  = static_cast<int>(0x8a8a0007u);
constexpr int      ARGUMENT_NULL             = static_cast<int>(0x8a8a0009u);
constexpr int      TEXTURE_NULL              = static_cast<int>(0x8a8a000au);
constexpr int      INVALID_TEXTURE           = static_cast<int>(0x8a8a000bu);
constexpr int      INVALID_PARAMETER         = static_cast<int>(0x8a8a000du);
constexpr int      UNSUPPORTED_RENDER_SIZE   = static_cast<int>(0x8a8a000eu);
constexpr int      NOT_AVAILABLE             = static_cast<int>(0x8a8a0012u);
constexpr int      INVALID_SHARED_RESOURCES  = static_cast<int>(0x8a8a0014u);
constexpr int      TOO_MANY_SHARED_RESOURCES = static_cast<int>(0x8a8a0015u);
constexpr uint64_t SHARED_BLOCK_COUNT        = 123;
constexpr uint32_t DISPATCH_DWORDS           = 0x800;

struct SharedParameters {
	MemoryParameters memory;
	uint16_t         max_width;
	uint16_t         max_height;
	uint32_t         reserved;
};

struct ContextParameters {
	uint32_t                 profile;
	uint32_t                 reserved;
	const void*              shared;
	const DirectMemoryBlock* blocks;
	uint64_t                 block_count;
	const char*              name;
	uint16_t                 width;
	uint16_t                 height;
	uint32_t                 color_space;
};
static_assert(offsetof(ContextParameters, width) == 0x28);

struct DispatchParameters {
	const uint32_t* output;
	const uint32_t* color;
	const uint32_t* motion;
	const uint32_t* depth;
	const uint32_t* exposure;
	const uint32_t* particle_mask;
	float           pre_exposure;
	uint32_t        x;
	uint32_t        y;
	uint32_t        width;
	uint32_t        height;
	float           jitter[2];
	float           motion_scale[2];
	float           motion_offset[2];
	float           depth_range[2];
	uint8_t         reset;
	uint8_t         reserved;
	uint8_t         encoding; // 0 is linear
	uint8_t         particle_bits;
	uint32_t        flags;
	float           sharpness; // (tools/upscaler-scan PSML_ABIS: +0x6c; inside the struct's 0x70 bytes either way)
};
static_assert(offsetof(DispatchParameters, x) == 0x34);
static_assert(offsetof(DispatchParameters, flags) == 0x68);
static_assert(offsetof(DispatchParameters, sharpness) == 0x6c && sizeof(DispatchParameters) == 0x70);

struct Context {
	bool     used;
	uint32_t width;
	uint32_t height;
	bool     dispatched;
	uint32_t color_space;
	uint32_t generation;
};

namespace Base = Loader::GtaPssr;
uint32_t dispatch_serial = 0;
uint64_t shared_start = 0;
std::vector<uint64_t> g_shared_offsets;
bool    g_initialized = false;
bool    g_shared      = false;
Context g_contexts[4] {};
uint32_t g_generation = 0;

bool Active(const Context* context) {
	for (const auto& c: g_contexts) if (context == &c) return c.used;
	return false;
}

int CheckSharedParameters(const void* out, const SharedParameters* params) {
	if (out == nullptr || params == nullptr) {
		return ARGUMENT_NULL;
	}
	if (params->memory.profile != 0) {
		return INVALID_PROFILE;
	}
	if (Base::IsGta() && (params->max_width != 3840 || params->max_height != 2160)) return INVALID_PARAMETER;
	if (Base::Enabled() && !Base::IsGta() &&
	    (params->max_width < 960 || params->max_width > 3840 || params->max_height < 540 || params->max_height > 2160)) {
		return INVALID_PARAMETER;
	}
	return params->max_width < 960 || params->max_width > 7680 || params->max_height < 540 ||
	               params->max_height > 4320
	           ? INVALID_PARAMETER
	           : OK;
}

int CheckContextParameters(const void* out, const ContextParameters* params) {
	if (out == nullptr || params == nullptr) {
		return ARGUMENT_NULL;
	}
	if (params->profile != 0) {
		return INVALID_PROFILE;
	}
	if (Base::IsGta() && (params->width != 3840 || params->height != 2160)) return INVALID_PARAMETER;
	if (Base::Enabled() && !Base::IsGta() &&
	    (params->width < 960 || params->width > 3840 || params->height < 540 || params->height > 2160)) {
		return INVALID_PARAMETER;
	}
	if (params->shared == nullptr || (Base::Enabled() && (!g_shared || params->shared != &g_shared))) {
		return INVALID_SHARED_RESOURCES;
	}
	return params->reserved != 0 || params->width == 0 || params->height == 0 ||
	               params->color_space >= 2
	           ? INVALID_PARAMETER
	           : OK;
}

uint64_t ActiveSharedBlockCount() {
	return (Base::Enabled() && !Base::IsGta() && Base::CustomBlocks()) ? Base::SessionSharedBlocks() : SHARED_BLOCK_COUNT;
}

uint64_t ContextBlockCount(const ContextParameters& params) {
	if (Base::Enabled() && !Base::IsGta() && Base::CustomBlocks()) return Base::SessionContextBlocks();
	const uint64_t bytes =
	    uint64_t {8} * ((params.width + 7u) & ~7u) * ((params.height + 7u) & ~7u) + 0x7f00;
	return (bytes + MEMORY_BLOCK_SIZE - 1) / MEMORY_BLOCK_SIZE;
}

int CheckDispatch(const Context* context, const CommandSpace* space,
                  const DispatchParameters* params) {
	if (!Active(context)) {
		return INVALID_CONTEXT;
	}
	if (params == nullptr) {
		return ARGUMENT_NULL;
	}
	if (params->reserved != 0) {
		return INVALID_PARAMETER;
	}
	if (params->output == nullptr) {
		return TEXTURE_NULL;
	}
	if (params->pre_exposure <= 0.0f || !std::isfinite(params->pre_exposure)) {
		return INVALID_PARAMETER;
	}
	if (params->width == 0 || params->height == 0 || params->width > context->width ||
	    params->height > context->height) {
		return UNSUPPORTED_RENDER_SIZE;
	}
	Graphics::ShaderTextureResource output, color;
	std::memcpy(output.fields, params->output, sizeof(output.fields));
	const auto size = Base::Enabled() && !Base::IsGta() ? Pssr::OutputSize(context->width, context->height, output.Width5() + 1u, output.Height5() + 1u)
	                                                    : std::pair<uint32_t, uint32_t> {context->width, context->height};
	if (output.Width5() + 1u < size.first || output.Height5() + 1u < size.second || params->width > size.first || params->height > size.second) {
		return INVALID_TEXTURE;
	}
	const auto is_valid = [](const Graphics::ShaderTextureResource& descriptor) {
		return Pssr::IsColorFormat(descriptor.Format()) &&
		       descriptor.Type() == Graphics::Prospero::ImageType::kColor2D &&
		       descriptor.BaseLevel() == 0 && descriptor.LastLevel() == 0 &&
		       descriptor.BaseArray5() == 0 && descriptor.Depth() == 0;
	};
	if (!is_valid(output)) {
		return INVALID_TEXTURE;
	}
	if (params->color == nullptr) {
		return TEXTURE_NULL;
	}
	std::memcpy(color.fields, params->color, sizeof(color.fields));
	if (!is_valid(color) || params->x > color.Width5() || params->width > color.Width5() + 1u - params->x ||
	    params->y > color.Height5() || params->height > color.Height5() + 1u - params->y) {
		return INVALID_TEXTURE;
	}
	return space->dwords < PACKET_DWORDS ? COMMAND_BUFFER_CORRUPTED : OK;
}

int KYTY_SYSV_ABI Initialize() {
	std::lock_guard lock(g_mutex);
	if (g_initialized) {
		return ALREADY_INITIALIZED;
	}
	if (!Loader::SystemContentIsTrinityMode() && !Base::Check(Base::Stage::Initialize)) {
		return NOT_AVAILABLE;
	}
	g_initialized = true;
	return OK;
}

int KYTY_SYSV_ABI GetSharedRequirements(MemoryRequirements* out, const SharedParameters* params) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (const int error = CheckSharedParameters(out, params); error != OK) {
		return error;
	}
	*out = {MEMORY_BLOCK_SIZE, MEMORY_BLOCK_SIZE, ActiveSharedBlockCount()};
	return OK;
}

int KYTY_SYSV_ABI CreateSharedResources(void** out, const SharedParameters* params) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (g_shared) {
		return TOO_MANY_SHARED_RESOURCES;
	}
	if (const int error = CheckSharedParameters(out, params); error != OK) {
		return error;
	}
	const uint64_t expected_shared = ActiveSharedBlockCount();
	if (params->reserved != 0 || params->memory.block_count != expected_shared) {
		return INVALID_PARAMETER;
	}
	if (Base::Enabled()) {
		const auto&    mem    = params->memory;
		const uint64_t budget = Libs::LibKernel::Memory::KernelGetDirectMemorySize();
		if (expected_shared == 0) {
			Base::Check(Base::Stage::Shared, 0, 0);
		} else if (Base::BlocksApart()) {
			if (!Base::Apart(mem.blocks, mem.block_count, expected_shared, budget)) {
				std::fprintf(stderr, "[pssr-base] refused non-contiguous shared allocation\n");
				return INVALID_SHARED_RESOURCES;
			}
			std::vector<uint64_t> offsets(mem.block_count);
			for (uint64_t i = 0; i < mem.block_count; ++i) offsets[i] = mem.blocks[i].offset;
			if (!Base::CheckBlocks(Base::Stage::Shared, offsets.data(), offsets.size())) {
				std::fprintf(stderr, "[pssr-base] refused non-contiguous shared blocks\n");
				return INVALID_SHARED_RESOURCES;
			}
			g_shared_offsets = std::move(offsets);
		} else {
			if (!Base::Contiguous(mem.blocks, mem.block_count, expected_shared, budget) ||
			    !Base::Check(Base::Stage::Shared, mem.blocks[0].offset, mem.block_count * MEMORY_BLOCK_SIZE)) {
				std::fprintf(stderr, "[pssr-base] refused shared allocation\n");
				return INVALID_SHARED_RESOURCES;
			}
			shared_start = mem.blocks[0].offset;
		}
	}
	g_shared = true;
	*out     = &g_shared;
	return OK;
}

int KYTY_SYSV_ABI ReleaseSharedResources(void* resources) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (Base::Enabled()) {
		if (!g_shared || resources != &g_shared || std::ranges::any_of(g_contexts, &Context::used)) return INVALID_SHARED_RESOURCES;
		Base::Check(Base::Stage::ReleaseShared);
	}
	g_shared_offsets.clear();
	g_shared = false;
	return OK;
}

int KYTY_SYSV_ABI GetContextRequirements(MemoryRequirements* out, const ContextParameters* params) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (const int error = CheckContextParameters(out, params); error != OK) {
		return error;
	}
	*out = {MEMORY_BLOCK_SIZE, MEMORY_BLOCK_SIZE, ContextBlockCount(*params)};
	return OK;
}

int KYTY_SYSV_ABI CreateContext(Context** out, const ContextParameters* params) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	auto* slot = std::ranges::find(g_contexts, false, &Context::used);
	if (slot == std::end(g_contexts)) {
		return TOO_MANY_SHARED_RESOURCES;
	}
	if (const int error = CheckContextParameters(out, params); error != OK) {
		return error;
	}
	if (params->block_count != ContextBlockCount(*params)) {
		return INVALID_PARAMETER;
	}
	if (Base::Enabled()) {
		const uint64_t expected = ContextBlockCount(*params);
		const uint64_t budget   = Libs::LibKernel::Memory::KernelGetDirectMemorySize();
		if (std::ranges::any_of(g_contexts, &Context::used)) return INVALID_PARAMETER;
		if (expected == 0) {
			Base::Check(Base::Stage::Context, 0, 0);
		} else if (Base::BlocksApart()) {
			if (!Base::Apart(params->blocks, params->block_count, expected, budget, g_shared_offsets.data(),
			                 g_shared_offsets.size())) {
				std::fprintf(stderr, "[pssr-base] refused non-contiguous context allocation\n");
				return INVALID_PARAMETER;
			}
			std::vector<uint64_t> offsets(params->block_count);
			for (uint64_t i = 0; i < params->block_count; ++i) offsets[i] = params->blocks[i].offset;
			if (!Base::CheckBlocks(Base::Stage::Context, offsets.data(), offsets.size())) {
				std::fprintf(stderr, "[pssr-base] refused non-contiguous context blocks\n");
				return INVALID_PARAMETER;
			}
		} else {
			// The counts are this HLE's own answers (GetSharedRequirements / GetContextRequirements); GTA VI's are 123 and 32.
			if (!Base::Contiguous(params->blocks, params->block_count, expected, budget)) return INVALID_PARAMETER;
			const auto start = params->blocks[0].offset;
			const auto bytes = params->block_count * MEMORY_BLOCK_SIZE;
			if ((start < shared_start + ActiveSharedBlockCount() * MEMORY_BLOCK_SIZE && shared_start < start + bytes) ||
			    !Base::Check(Base::Stage::Context, start, bytes)) return INVALID_PARAMETER;
		}
	}
	if (++g_generation == 0) ++g_generation;
	*slot = {true, params->width, params->height, false, params->color_space, g_generation};
	*out  = slot;
	return OK;
}

int KYTY_SYSV_ABI ReleaseContext(Context* context) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (!Active(context)) return INVALID_CONTEXT;
	if (Base::Enabled()) Base::Check(Base::Stage::ReleaseContext);
	context->used = false;
	return OK;
}

int KYTY_SYSV_ABI GetDispatchDwords(const Context* context, uint32_t* out) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (!out) return ARGUMENT_NULL;
	if (Base::Enabled() && !Active(context)) return INVALID_CONTEXT;
	*out = DISPATCH_DWORDS;
	return OK;
}

// A refused dispatch of a base-mode title leaves its output unwritten: say what was refused, once per distinct case
// (g_mutex held; 32 at most), not once per frame.
void LogRejected(const Context* context, const DispatchParameters* params, int error) {
	static std::vector<std::array<uint32_t, 22>> seen;
	std::array<uint32_t, 22>                     key {};
	key[0] = static_cast<uint32_t>(error);
	if (params != nullptr) {
		key[1] = params->width;
		key[2] = params->height;
		key[3] = params->x;
		key[4] = params->y;
		if (params->output != nullptr) std::memcpy(&key[5], params->output, 32);
		if (params->color != nullptr) std::memcpy(&key[13], params->color, 32);
	}
	// (not the addresses, which change from frame to frame)
	key[5] = key[13] = 0;
	key[6] &= ~0xffu;
	key[14] &= ~0xffu;
	if (seen.size() >= 32 || std::ranges::find(seen, key) != seen.end()) return;
	seen.push_back(key);
	const auto text = [](const uint32_t* t, char* out, size_t n) {
		if (t == nullptr) {
			std::snprintf(out, n, "null");
			return;
		}
		Graphics::ShaderTextureResource r;
		std::memcpy(r.fields, t, sizeof(r.fields));
		std::snprintf(out, n, "%ux%u fmt=%u type=%u mips=%u..%u base_array=%u depth=%u", r.Width5() + 1u, r.Height5() + 1u,
		              unsigned(r.Format()), unsigned(r.Type()), unsigned(r.BaseLevel()), unsigned(r.LastLevel()),
		              unsigned(r.BaseArray5()), unsigned(r.Depth()));
	};
	char output[128], color[128];
	text(params != nullptr ? params->output : nullptr, output, sizeof(output));
	text(params != nullptr ? params->color : nullptr, color, sizeof(color));
	std::fprintf(stderr, "[pssr-base] dispatch rejected 0x%x: context %ux%u render %ux%u+%u+%u output [%s] color [%s]\n",
	             unsigned(error), Active(context) ? context->width : 0u, Active(context) ? context->height : 0u, key[1], key[2],
	             key[3], key[4], output, color);
}

int KYTY_SYSV_ABI GetDispatchPackets(Context* context, const CommandSpace* space,
                                     const DispatchParameters* params) {
	std::lock_guard lock(g_mutex);
	if (!g_initialized) {
		return NOT_INITIALIZED;
	}
	if (!space || !space->cmd) return ARGUMENT_NULL;
	if (const int error = CheckDispatch(context, space, params); error != OK) {
		if (Base::Enabled()) LogRejected(context, params, error);
		if (space->dwords != 0) {
			space->cmd[0] = KYTY_PM4(space->dwords, Pm4::IT_NOP, Pm4::R_ZERO);
		}
		return error;
	}
	constexpr uint32_t DILATED_MOTION = 1u << 2;
	// Reverse depth and auto exposure are bits 0 and 1.
	uint32_t flags = params->flags & (Pssr::kReverseDepth | Pssr::kAutoExposure);
	if (params->encoding != 0 || (params->flags & DILATED_MOTION) != 0) {
		flags |= Pssr::kSpatialOnly;
	}
	// A context's first dispatch starts its history.
	if (!std::exchange(context->dispatched, true)) {
		flags |= Pssr::kReset;
	}
	auto ext = NewExtension(Pssr::Source::Mfsr2, params->flags, context->width, context->height);
	if (Base::Enabled() && !Base::IsGta()) { // the size this dispatch writes, which can be below the context's
		Graphics::ShaderTextureResource output;
		std::memcpy(output.fields, params->output, sizeof(output.fields));
		const auto size = Pssr::OutputSize(context->width, context->height, output.Width5() + 1u, output.Height5() + 1u);
		ext.context_width = size.first, ext.context_height = size.second;
	}
	CopyDescriptor(ext.particle_mask, params->particle_mask);
	ext.motion_offset[0] = params->motion_offset[0];
	ext.motion_offset[1] = params->motion_offset[1];
	ext.depth_range[0]   = params->depth_range[0];
	ext.depth_range[1]   = params->depth_range[1];
	ext.sharpness        = params->sharpness;
	ext.particle_bits    = params->particle_bits;
	ext.encoding         = params->encoding;
	ext.color_space      = context->color_space;
	ext.context_generation = context->generation;
	ext.present |= Pssr::kHasColorSpace;
	if (ext.depth_range[0] != 0.0f || ext.depth_range[1] != 0.0f) {
		ext.present |= Pssr::kHasDepthRange;
	}
	if (!Pssr::Finite2(ext.depth_range)) {
		ext.issues |= Pssr::kNonFiniteDepthRange;
	}
	if (ext.sharpness != 0.0f) {
		ext.present |= Pssr::kHasSharpness;
	}
	if (!std::isfinite(ext.sharpness)) {
		ext.issues |= Pssr::kNonFiniteSharpness;
	}
	if (ext.particle_bits != 0) {
		ext.present |= Pssr::kHasParticleBits;
	}
	if (ext.encoding != 0) {
		ext.present |= Pssr::kHasEncoding;
	}
	auto request  = MakeRequest(context, *params, flags, params->pre_exposure);
	request.flags = CheckInputs(request, ext, request.flags);
	if (Base::Enabled()) {
		if ((Base::IsGta() ? space->dwords != DISPATCH_DWORDS : space->dwords < PACKET_DWORDS) || !g_shared) {
			return COMMAND_BUFFER_CORRUPTED;
		}
		if (!dispatch_serial && !Base::Check(Base::Stage::Dispatch)) return INVALID_CONTEXT;
		if (++dispatch_serial == 0) ++dispatch_serial;
		ext.dispatch_id = dispatch_serial;
		ext.title_reset = params->reset;
		static const bool trace_pssr = [] {
			const auto* opt = std::getenv("KYTY_PSSR_TRACE");
			return opt && std::strcmp(opt, "1") == 0;
		}();
		if (trace_pssr || ext.dispatch_id == 1) {
			const auto shape = [](const uint32_t (&words)[8]) {
				const auto t = Descriptor(words);
				char b[128];
				if (t.IsNull()) return std::string("null");
				std::snprintf(b, sizeof(b), "[%u,%u,%u,%u,%u,%u]", t.Width5() + 1u, t.Height5() + 1u,
				              unsigned(t.Format()), unsigned(t.TileMode()), unsigned(t.MetaCompress()), t.DstSelXYZW());
				return std::string(b);
			};
			std::fprintf(stderr, R"({"event":"mfsr2_dispatch","source":%u,"generation":%u,"rect":[%u,%u,%u,%u],)"
			             R"("jitter":[%.9g,%.9g],"mv":[%.9g,%.9g],"offset":[%.9g,%.9g],"pre":%.9g,"range":[%.9g,%.9g],)"
			             R"("reset":%u,"flags":%u,"space":%u,"issues":%u,"encoding":%u,"sharpness":%.9g,"bits":%u,)"
			             R"("out":%s,"color":%s,"depth":%s,"motion":%s,"exposure":%s,"particle":%s})" "\n",
			             ext.dispatch_id, ext.context_generation, request.x, request.y, request.width, request.height,
			             request.jitter[0], request.jitter[1], request.motion_scale[0], request.motion_scale[1],
			             ext.motion_offset[0], ext.motion_offset[1], request.pre_exposure, ext.depth_range[0], ext.depth_range[1],
			             ext.title_reset, ext.title_flags, ext.color_space, ext.issues, ext.encoding, ext.sharpness, ext.particle_bits,
			             shape(request.output).c_str(), shape(request.input).c_str(), shape(request.depth).c_str(),
			             shape(request.motion).c_str(), shape(request.exposure).c_str(), shape(ext.particle_mask).c_str());
		}
	}
	WritePacket(*space, request, ext);
	return OK;
}

} // namespace

LIB_DEFINE(InitPsmlMfsr2_1) {
	LIB_FUNC("o+NM86gEwFE", Initialize);
	LIB_FUNC("1ic5q-kdOsc", GetSharedRequirements);
	LIB_FUNC("gMduXCLYrNg", CreateSharedResources);
	LIB_FUNC("0GAw7SmkwII", ReleaseSharedResources);
	LIB_FUNC("5z2gBlqxJ+0", GetContextRequirements);
	LIB_FUNC("m9JLPc3wOQw", CreateContext);
	LIB_FUNC("Kyy1baXgaVU", ReleaseContext);
	LIB_FUNC("ZLL31lzzxr4", GetDispatchDwords);
	LIB_FUNC("lrJwpLjKXRc", GetDispatchPackets);
}

} // namespace Mfsr2

LIB_DEFINE(InitPsml_1) {
	LIB_FUNC("3WVD91e12ZQ", Initialize);
	LIB_FUNC("+2KpvixvL6E", GetSharedRequirements);
	LIB_FUNC("eWoKNeB6V-k", CreateSharedResources);
	LIB_FUNC("jEevBXmagOQ", ReleaseSharedResources);
	LIB_FUNC("EO9YQXmJEN8", GetContextRequirements);
	LIB_FUNC("IMlj247LdTo", GetContextRequirements);
	LIB_FUNC("sjTyYheKTrU", GetContextRequirements);
	LIB_FUNC("ArakEpzsZo0", GetContextRequirements);
	LIB_FUNC("VGjrQa-WqdU", GetContextRequirements);
	LIB_FUNC("2ecEbQaf9VU", CreateFixedContext);
	LIB_FUNC("vUk2pWMx3KQ", CreatePrivateContext);
	LIB_FUNC("gxv3i+MTEzU", CreateSharedContext);
	LIB_FUNC("fccGInHrj8A", CreateSharedContext);
	LIB_FUNC("JaLBe0P3jSU", ReleaseContext);
	LIB_FUNC("AHalTX9wFZY", GetPacketSize);
	LIB_FUNC("RUNLFro+qok", LegacyDispatch);
	LIB_FUNC("94iBp3KvIuI", Dispatch);
	LIB_FUNC("GHna9-DvnUk", GetMipmapBias);
	LIB_FUNC("GJY0MvuTcs8", ValidateContext);
	LIB_FUNC("LXq+6mIxpCw", ValidateContext);
	LIB_FUNC("FSGaTQze0UY", ValidateContext);
	Mfsr2::InitPsmlMfsr2_1(s);
}

} // namespace Libs::LibPsml
