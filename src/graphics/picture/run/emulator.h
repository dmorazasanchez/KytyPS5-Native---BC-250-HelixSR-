// What one game's run needs of the rest of Kyty: the only way out of graphics/picture/ from here (what the modules below need is given to each of them:
// gpu/guestRead.h, gpu/kfd.h). native_gpu/nativeUpscaler.cpp fills it, before anything of the run is made. Any thread may call any of them; none waits,
// but for LentMemory's two.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "graphics/picture/adapters/capturedFrame.h"
#include "graphics/picture/adapters/pssr/packetCheck.h"
#include "graphics/picture/base/base.h"
#include "graphics/picture/gpu/controlPage.h"
#include "graphics/picture/ledger/missingGuides.h"
#include "graphics/picture/memory/lentMemory.h"
#include "graphics/picture/titles/renderSize.h"

namespace Picture::Run {

struct Emulator {
	// ---- The loader ----
	std::string (*title_id)() = nullptr; // empty before the game's own description of itself has been read
	bool (*pro_mode)()        = nullptr; // Kyty plays a PS5 Pro
	// The render sizes that were written into the game's table of modes at this start, and as levels. `last_pass`, `start_plan`: Titles::LevelsWritten's.
	// Once the game's code is in place.
	struct ModeSizes {
		Titles::WrittenLevels levels;
		int                   width = 0, height = 0, cinematic_width = 0, cinematic_height = 0; // 0: the game's own
		bool                  live = false; // they can change in play
	};
	std::optional<ModeSizes> (*mode_sizes)(bool last_pass, bool start_plan) = nullptr; // none: the loader has not got there yet
	// PSSR on a base console, where the game never asks for it by itself: opened by the loader, for executables that it knows (loader/pssrUnlock.h).
	Adapters::Pssr::BaseSession (*pssr_session)() = nullptr;
	Size (*pssr_largest_render)()                 = nullptr; // that the game's own dynamic resolution allows now; {0, 0}: not known, or it has none
	bool (*pssr_undecided)()                      = nullptr; // it was asked for, and the game's code is not in place yet
	// An engine whose bounds of its dynamic resolution the loader holds (loader/renderDrsBounds.h).
	void (*want_upsampling)(bool on) = nullptr; // its own TAA writes at the output's size
	bool (*writes_own_target)()      = nullptr; // it takes the height of "Upscale to" itself

	// ---- The presenter ----
	int (*sharpen_step)()                              = nullptr; // the Sharpening row: -1 the game's, 0 off, 1 to 10
	void (*set_sharpen_step)(int step, bool upscaler)  = nullptr; // `upscaler`: that sharpens, and the filter after the picture is off
	uint32_t (*mako_variant)()                         = nullptr; // counts the changes of the row that says which MAKO FG runs

	// ---- The translator and the memory ----
	void (*wake_held)()                   = nullptr; // look at the gates again (Upscale::FrameWorker::Hooks, as the next)
	bool (*graphics_waits_for)(int fence) = nullptr;
	Memory::LentMemory::Ops lend;

	// ---- Native inline QSSR (native_gpu/nativeQssr.h) ----
	struct QssrStart {
		uint32_t max_render_w = 0, max_render_h = 0, output_w = 0, output_h = 0;
		uint32_t color_format = 71, depth_format = 22, motion_format = 29, output_format = 36, color_space = 0;
		bool     scratch_color = false, scratch_depth = false, scratch_motion = false, scratch_output = false;
	};
	struct QssrStarted {
		bool                    ok = false, no_room = false;
		uint64_t                total_bytes = 0;
		uint32_t                ctx_w = 0, ctx_h = 0;
		std::array<uint32_t, 8> color_t {}, depth_t {}, motion_t {}, output_t {};
		std::function<void()>   release;
	};
	struct QssrFrame {
		std::array<uint32_t, 8> color {}, depth {}, motion {}, output {}, exposure {};
		bool                    has_exposure = false;
		uint32_t                render_x = 0, render_y = 0, render_w = 0, render_h = 0;
		float                   jitter[2] {}, mv_scale[2] {1.0f, 1.0f}, mv_offset[2] {};
		float                   pre_exposure = 1.0f, near_z = 0.1f, far_z = 10000.0f, sharpness = 0.0f;
		bool                    reset = false, reverse_depth = true, auto_exposure = false, perceptual_srgb = false, compute_ring = false;
	};
	struct QssrOps {
		bool (*available)()                                                    = nullptr;
		bool (*output_format_ok)(uint32_t format)                              = nullptr;
		QssrStarted (*start)(const QssrStart& cfg)                             = nullptr;
		bool (*emit)(const QssrFrame& in, std::vector<uint32_t>& out_ib)       = nullptr;
	} qssr;

	// ---- Native KFD FSR 3.1.4 frame generation ----
	bool (*kfd_fg_available)() = nullptr;

	// ---- The frame ledger (KYTY_FRAME_LEDGER, native_gpu/frameLedgerHooks.h) ----
	void (*call_began)(uint64_t packet)                             = nullptr; // the game's own upscaling begins here
	void (*output_written)(const uint32_t (&output)[8])             = nullptr; // the output image (its T#) of a PSSR packet
	void (*picture_made)(const Adapters::CapturedFrame& frame)      = nullptr; // into the frame's output
	NoGuides (*guides_missing)(bool wanted)                         = nullptr; // for some time; `wanted`: something takes guides now
	bool (*stamps)()                                                = nullptr; // frames are numbered in the picture, with a program of the control page
	void (*stamp_with)(const Gpu::ControlPage* page)                = nullptr; // null: there is none
};

} // namespace Picture::Run
