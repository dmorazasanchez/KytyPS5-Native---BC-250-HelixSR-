// What the emulator is answered with: plain data, for the five headers it calls (record.h, marks.h, present.h, desk.h, start.h) and those who answer.
#pragma once

#include <cstdint>
#include <vector>

namespace Picture::Run {

// What the draw that puts a scene and its effects together gets (Frames::TakeEffectsPass).
struct EffectsDraw {
	uint32_t user_data = 0; // the pair of user data registers from this one on
	uint64_t table     = 0; // must point here
	uint64_t images_of = 0; // the draw reads one of the upscaler's images, of this TAA run: its id goes to EffectsDrawDoneAddr behind the draw. 0: none
};

// The work that is put into the game's commands at one of its passes: `before`, a gate, `after`.
struct Boundary {
	uint64_t              id       = 0;     // the frame; 0: work that nothing waits for
	uint64_t              gate     = 0;     // host address of the word that the CPU opens when the upscaler has answered; 0: no gate
	uint32_t              gate_ref = 0;     // open when *gate == gate_ref
	std::vector<uint32_t> before;           // PM4: images copied, or the whole work without a gate
	std::vector<uint32_t> after;            // PM4: the upscaler's picture copied back, if it has made one; may be empty
	bool                  skip_dispatch = false; // the game's pass is dropped
	bool                  upscaled      = false; // the upscaler (gated or inline) produced this frame's picture
	bool                  reads_later   = false; // the draw that follows reads the upscaler's image itself (TakeComposite)
	uint64_t              retire_id     = 0;     // not 0: OutputComplete(retire_id) is wanted once the GPU has passed `after`
	bool                  reads_images  = false; // without a gate, but `before` reads the upscaler's images
	uint64_t              early_copies  = 0;     // without a gate, but `before` writes them: the frame (EarlyCopiesDoneAddr)
};

// Which dispatches are the first packets of an upscale call that the title data names (UpscaleCallsBy).
enum class UpscaleCalls : uint8_t { None, ByShader, ByPacket };

// The Home menu's Render resolution rows on a mapped table (RenderResolutionState).
struct RenderResolutionInfo {
	int  kind = 0, value = 0;          // the choice in effect (RenderResolution::Kind, its value)
	int  mode_best_h = 0;              // the current mode's best height as last seen (a probe, or its clamp); 0 unknown
	int  game_lo_h = 0, game_hi_h = 0; // heights the game chose itself lately (no override); 0 unknown
	int  now_h = 0;                    // the render height now; 0 unknown
	bool probing = false;
};

// What the scan of a command buffer that runs as the game wrote it looks for (PassthroughHookMask), and how often it takes the passes with a shader out
// (PassthroughHookShader; Adapters::Cut): never, every time, once a frame (two kinds, counted apart), once a frame and once a display buffer.
enum : uint32_t { kPtHookShader = 1u, kPtHookDisplay = 2u, kPtHookPacket = 4u, kPtHookDepth = 8u };
enum : uint32_t { kPtShaderNone = 0u, kPtShaderCut = 1u, kPtShaderOnce = 2u, kPtShaderOnceB = 3u, kPtShaderHl = 4u };

} // namespace Picture::Run
