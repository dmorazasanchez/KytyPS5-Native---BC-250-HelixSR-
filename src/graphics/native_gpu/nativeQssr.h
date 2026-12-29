// Native inline runtime for Sony's QSSR (libScePsmlMfsr2b.prx, extracted from Control Resonant).
// Runs directly on the BC-250 Oberon GPU (GFX10.13) inside the game's command stream with zero
// Wine/Vulkan staging copies and zero CPU-GPU gate stalls.
//
// Threading:
//   Available() / PrxPath(): any thread (fast stat / cached path).
//   Start() / Release():     Session's start and stop threads ONLY (never RECORD/MARK/PRESENT).
//   Emit():                  RECORD thread (~0.25 ms, no file I/O, no GPU allocation).
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Libs::Graphics::NativeGpu {

struct QssrStartConfig {
	uint32_t max_render_w = 0;
	uint32_t max_render_h = 0;
	uint32_t output_w     = 0;
	uint32_t output_h     = 0;
	uint32_t color_format  = 71; // k16_16_16_16Float
	uint32_t depth_format  = 22; // k32Float
	uint32_t motion_format = 29; // k16_16Float
	uint32_t output_format = 36; // k11_11_10Float
	uint32_t color_space   = 0;  // 0 = Rec709, 1 = Rec2020
	bool     scratch_color  = false;
	bool     scratch_depth  = false;
	bool     scratch_motion = false;
	bool     scratch_output = false;
};

struct QssrStarted {
	bool                              ok            = false;
	bool                              no_room       = false;
	uint64_t                          total_bytes   = 0;
	uint32_t                          ctx_w         = 0;
	uint32_t                          ctx_h         = 0;
	// 8-dword GFX10 T# descriptors for allocated scratch textures (zeroed if not allocated).
	std::array<uint32_t, 8>           color_t {};
	std::array<uint32_t, 8>           depth_t {};
	std::array<uint32_t, 8>           motion_t {};
	std::array<uint32_t, 8>           output_t {};
	// Opaque release callback invoked once SharedImages proves the GPU has finished all frames.
	std::function<void()>             release;
};

struct QssrDispatchInput {
	std::array<uint32_t, 8> color {};
	std::array<uint32_t, 8> depth {};
	std::array<uint32_t, 8> motion {};
	std::array<uint32_t, 8> output {};
	std::array<uint32_t, 8> exposure {};
	bool                    has_exposure    = false;
	uint32_t                render_x        = 0;
	uint32_t                render_y        = 0;
	uint32_t                render_w        = 0;
	uint32_t                render_h        = 0;
	float                   jitter[2]       = {0.0f, 0.0f};
	float                   mv_scale[2]     = {1.0f, 1.0f};
	float                   mv_offset[2]    = {0.0f, 0.0f};
	float                   pre_exposure    = 1.0f;
	float                   near_z          = 0.1f;
	float                   far_z           = 10000.0f;
	float                   sharpness       = 0.0f;
	bool                    reset           = false;
	bool                    reverse_depth   = true;
	bool                    auto_exposure   = false;
	bool                    perceptual_srgb = false;
	bool                    compute_ring    = false;
};

namespace NativeQssr {

// Resolves the path to libScePsmlMfsr2b.prx (KYTY_QSSR_PRX, XDG_DATA_HOME/HOME, or beside binary).
std::string PrxPath();
// Fast file-existence check for the Home menu and start-time checks.
bool Available();
// Whether GFX10 image format `fmt` is natively accepted by libScePsmlMfsr2b as m_outputColor.
bool OutputFormatSupported(uint32_t fmt);
// Starts a QSSR context + CB ring + optional 256B-tiled scratch textures. Call only on start thread.
QssrStarted Start(const QssrStartConfig& cfg);
// Emits translated native BC-250 compute PM4 packets for one frame directly into `out_ib`.
// Returns false on invalid inputs or missing active context (caller falls back cleanly).
bool Emit(const QssrDispatchInput& in, std::vector<uint32_t>& out_ib);

} // namespace NativeQssr

} // namespace Libs::Graphics::NativeGpu
