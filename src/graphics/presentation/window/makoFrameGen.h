// Kyty frame generation, presenter side: MAKO FG (by Eugenio Segala, github.com/eugeniosegala/MAKO), a frame
// interpolation model that runs in its own program, mako-fg-host. The user installs that program (binary-only,
// non-commercial terms; the setting that turns it on must name "MAKO FG"); KYTY_MAKO_FG_HOST gives its path. Kyty links
// none of its code: it starts the program, talks to it over a socket in the program's documented message format and
// shares frames with it as exported Vulkan images and one timeline semaphore.
//
// MAKO FG needs only the two real frames and the time between them: no depth, motion vectors or HUD-less frame, so it
// works for titles without a frame-generation profile. 2x as FSR 3's 2x (frameGen.h): the generated frame at the
// flip's vblank, the real one at the next.
//
// Switches (read once): KYTY_FRAMEGEN=mako (off by default); KYTY_MAKO_FG_HOST=<path of mako-fg-host> (else the
// program the Decky plugin's Setup tab downloads into KytyPS5-Native/mako-fg/program, makoModel.h HostPath);
// KYTY_MAKO_FG_PACKAGE=<model directory> (optional, else the program's own); KYTY_MAKO_FG_MODE=quality | balanced
// (default) | performance | extra-performance (how often motion is searched: every 1st, 2nd, 3rd, 4th pair);
// KYTY_MAKO_FG_FLOW=25..100 (motion-analysis resolution in %, default 80 up to 1440 lines and less above, as MAKO).
//
// LSFG (Backend::Lsfg; KYTY_FRAMEGEN=lsfg or the menu's LSFG (2x)): Lossless Scaling's frame generation model, read from
// the user's own Lossless.dll, run by MAKO Renderer's backend (mako-backend, GPL-3.0-or-later, the lsfg-vk lineage) in
// libkyty-lsfg.so (tools/kyty-lsfg), which Kyty dlopens. The same backend serves mako-fg-host, so LSFG takes this
// file's path unchanged: the same shared images, timeline values, copy pass and presenter pacing, with libkyty-lsfg.so's
// calls in place of the program's socket messages. The library runs the model on its own Vulkan device in Kyty's
// process. Where the title's profile gives a HUD-less frame (the frame generation guides), LSFG interpolates the
// HUD-less frames and the UI is put back from the real frame (lsfgHudIn.comp, lsfgHudOut.comp), so the HUD is not
// warped. Switches (read when a context opens; the debug control socket's "framegen lsfg key=value" sets them live):
// KYTY_FRAMEGEN_LSFG_PERF=1 (the Performance model), KYTY_FRAMEGEN_LSFG_FLOW=0.25..1 (Flow Scale, default 1),
// KYTY_FRAMEGEN_FP16=0 (FP32), KYTY_FRAMEGEN_LSFG_HUDLESS=0 (no HUD-less feed), KYTY_FRAMEGEN_LSFG_DLL (Lossless.dll;
// default Steam's Lossless Scaling, then ~/Lossless.dll), KYTY_LSFG_LIB (the library; default next to the emulator, then
// ~/.local/lib/kyty-lsfg/), KYTY_FRAMEGEN_LSFG_UI_THRESHOLD (UI difference in steps of the format, default 1.5),
// KYTY_FRAMEGEN_LSFG_UI_DEBUG=1 (tints the UI pixels), KYTY_FRAMEGEN_LSFG_TIMING=1 (the backend's GPU times every 300
// frames).
#pragma once

#include "graphics/host_gpu/graphicContext.h"

#include <cstdint>
#include <memory>

namespace NativeUpscaler {
struct FgFrame;
} // namespace NativeUpscaler

namespace Libs::Graphics {
class CommandScheduler;
struct SubmitInfo;
} // namespace Libs::Graphics

namespace Libs::Graphics::MakoFrameGen {

// KYTY_FRAMEGEN=mako (read once). Device creation asks for VK_KHR_external_semaphore_fd only then.
[[nodiscard]] bool Selected();
// KYTY_MAKO_FG_PACE not 0 (see PaceMode): with VRR, the real frame is shown at its own time after the generated one
// went ahead of it, between flips. 0: as FSR 3's 2x, the real frame waits for the next tick (with VRR: the next flip,
// just before the next generated frame, so it stays one refresh and the generated one the rest).
[[nodiscard]] bool Paced();
// KYTY_MAKO_FG_PACE: 0 off, 1 half an interval after the generated frame is done, 2 (default) the midpoint between
// it and the next generated frame's predicted time.
[[nodiscard]] int PaceMode();
// KYTY_FRAMEGEN=mako_dynamic (read once; implies Selected()): MAKO FG at the dynamic cadence (gaps.md G52).
[[nodiscard]] bool DynamicSelected();
// Why LSFG cannot run on this PC ("missing:lsfg_library", "missing:lsfg_dll"; the image pipeline's reason codes), or
// "" when libkyty-lsfg.so and a Lossless.dll are found (files only, checked once; nothing is loaded).
[[nodiscard]] const char* LsfgMissing();

enum class Backend : int {
	Mako, // MAKO FG: Kyty's runtime or mako-fg-host (KYTY_MAKO_FG_RUNTIME)
	Lsfg, // LSFG through libkyty-lsfg.so
};

struct FrameRef {
	vk::ImageView view   = nullptr;
	vk::Extent2D  extent {};
	bool          hdr    = false; // BT.2100 PQ in A2B10G10R10
	bool          linear = false; // linear SDR values
	vk::Format    format = vk::Format::eUndefined;
	uint64_t      guides = 0; // the frame's guide boundary (Frame::fg_boundary), for KYTY_MAKO_FG_RUNTIME=kyty
	vk::Image     image  = nullptr; // the view's image (KYTY_MAKO_FG_DUMP copies the output from it)
};

// Kyty's own runtime (makoRuntime.h), used by a Generator in place of the program under KYTY_MAKO_FG_RUNTIME=kyty.
class Local;
struct LocalDeleter {
	void operator()(Local* p) const;
};
using LocalPtr = std::unique_ptr<Local, LocalDeleter>;

class Generator final {
public:
	Generator(GraphicContext& graphics, CommandScheduler& scheduler, Backend backend = Backend::Mako);
	~Generator();
	Generator(const Generator&)            = delete;
	Generator& operator=(const Generator&) = delete;

	// The program is missing, did not start, does not speak this protocol or was lost: no frame generation until the
	// setting is switched off and on again (which makes a new Generator).
	[[nodiscard]] bool Failed() const;
	[[nodiscard]] bool IsLsfg() const;
	// The next frame starts a new history (a pause, an unusable frame): it is not interpolated with the one before.
	void Reset();

	// Step 1, with `real` in SHADER_READ_ONLY_OPTIMAL: records the copy of the real frame into the next shared input and
	// adds the timeline value its submission signals to `submit`. False: nothing recorded (present `real` alone).
	[[nodiscard]] bool RecordInput(vk::CommandBuffer command, const FrameRef& real, SubmitInfo* submit);
	// Step 2, after that submission: asks the program for the frame halfway between the last two inputs. True: one is
	// coming, and RecordOutput must follow (in a later command buffer). False on the first frame of a history (it only
	// primes) or a failure.
	[[nodiscard]] bool Schedule();
	// Step 3, with `output` (storage usage, same extent) in GENERAL: records the copy of the generated frame into it
	// and adds the wait for it to `submit`.
	void RecordOutput(vk::CommandBuffer command, const FrameRef& output, SubmitInfo* submit);
	// The presenter tick of a submission that used the shared images (they are freed only after it).
	void Submitted(uint64_t tick);

	// Dynamic cadence (KYTY_FRAMEGEN=mako_dynamic, Kyty's runtime only: CanDynamic), driven by the presenter's
	// DynamicTick in place of steps 1-3: guides are taken when a real frame is queued (TakeGuides, held until its pair
	// is formed; FgRelease drops them), each real frame goes in once, in order (RecordInputDynamic consumes `guides`,
	// null: none), Schedule says whether the pair can be interpolated, and any number of frames at times t in (0, 1)
	// may follow (RecordOutputAt, in the same or later command buffers) until the next input.
	[[nodiscard]] bool CanDynamic() const;
	[[nodiscard]] bool TakeGuides(NativeUpscaler::FgFrame* out, uint64_t boundary);
	[[nodiscard]] bool RecordInputDynamic(vk::CommandBuffer command, const FrameRef& real, const NativeUpscaler::FgFrame* guides);
	void               RecordOutputAt(vk::CommandBuffer command, const FrameRef& output, float t);

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
	LocalPtr              m_local;
	bool                  m_in_use = false;
};

} // namespace Libs::Graphics::MakoFrameGen
