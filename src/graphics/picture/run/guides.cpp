#include "graphics/picture/run/guides.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <utility>

#include "graphics/picture/adapters/calibration/calibrator.h"
#include "graphics/picture/adapters/capturedFrame.h"
#include "graphics/picture/adapters/guideCopy.h"
#include "graphics/picture/adapters/hud/hdrHud.h"
#include "graphics/picture/adapters/hud/ways.h"
#include "graphics/picture/base/base.h"
#include "graphics/picture/control/frameGenStatus.h"
#include "graphics/picture/control/fsr3Settings.h"
#include "graphics/picture/control/makoSwitches.h"
#include "graphics/picture/control/settings.h"
#include "graphics/picture/control/switches.h"
#include "graphics/picture/framegen/generatorChoice.h"
#include "graphics/picture/framegen/guideFrame.h"
#include "graphics/picture/framegen/guideLayout.h"
#include "graphics/picture/framegen/roleImages.h"
#include "graphics/picture/framegen/stage.h"
#include "graphics/picture/gpu/lateBuffer.h"
#include "graphics/picture/memory/systemMemory.h"
#include "graphics/picture/run/choices.h"
#include "graphics/picture/run/report.h"
#include "graphics/picture/run/title.h"
#include "graphics/picture/titles/renderSize.h"

namespace Picture::Run {

namespace {
using Control::FrameGenMode;
using Control::FrameGenName;
using Control::IsMako;
using FrameGen::Maker;
namespace Hud = Adapters::Hud;
} // namespace

Guides::Guides(Title& title, Choices& choices, OwnPage& page, const Emulator& emulator, std::function<FrameGen::Stage::Facts()> facts)
    : title_(title), choices_(choices), emulator_(emulator), copy_(page.Page(), images_),
      stage_({.facts         = std::move(facts),
              .plan          = [this](const FrameGen::Choice& choice, Size output) { return PlanFor(choice, output); },
              .memory        = [] { return Memory::ReadSystemMemory(true); },
              .before_guides = [&page] { return page.Open(); },
              .changed       = [this] { Tell(); }},
             images_, title.Switches().framegen.memory_guard) {}

FrameGen::Choice Guides::ChoiceOf(FrameGenMode mode) const {
	const auto& m = Of(mode);
	return {m.maker, m.dynamic, IsMako(mode) ? emulator_.mako_variant() : 0u};
}
// (Kyty's runtime for MAKO FG's model, KYTY_MAKO_FG_VARIANT=flow or game, does.)
bool Guides::ReadsGuides(const FrameGen::Choice& choice) {
	return choice.maker != Maker::None && (choice.maker != Maker::Mako || Control::Mako::LocalSelected());
}

// ---- What the stage asks for ----
// With MAKO FG the switch KYTY_MAKO_FG_GUIDE_LINES takes the place of the 720 lines: it builds its flow at the size of the guides. A 1080p render
// gets 960x540 at 720 and 1920x1080 at 1080 (guideLayout.h), which costs planes of 2.2 times the size and a flow tensor of 66 MB instead of 17.
uint32_t Guides::Lines(bool mako) const {
	return FrameGen::GuideLines(title_.Calibrating(), title_.Profile().framegen.guide_lines, mako ? title_.Switches().framegen.mako_lines : 0u);
}
// The guide buffer for a title that shows `output`. A profile with a calibration gets two more planes, for its luminance; with
// KYTY_FRAMEGEN_TRIM_CAL_PLANES=1 (dmorazasanchez, 4ef35f53: 45 MiB at 720 lines) only while it still measures.
FrameGen::GuideAsk Guides::AskFor(bool mako, Size output) const {
	// The most the title renders at: what the chosen preset fixes, else the output (its own dynamic resolution goes up to it).
	const auto level = Titles::LevelSize(choices_.Now().level); // (presets apply to 4K output only: titles/resolutionTable.h)
	return {.render      = output == Titles::kFullOutput && level.w != 0 ? level : output,
	        .lines       = Lines(mako),
	        .sets        = FrameGen::kSets,
	        .planes      = (title_.Switches().framegen.trim_planes ? title_.Calibrating() : title_.Profile().calibration.has_value()) ? 4u : 2u,
	        .without_hud = Hud::HasWay(title_.Profile()) ? output : Size {}};
}
FrameGen::Stage::Plan Guides::PlanFor(const FrameGen::Choice& choice, Size seen) const {
	const auto& title  = title_.Profile();
	const bool  hud    = Hud::HasWay(title), local = Control::Mako::LocalSelected();
	Size        output = seen != Size {} ? seen : Titles::kFullOutput;
	// (a picture without HUD is as large as the display, which can be larger than the output of the first frame)
	if (hud) output = {std::max(Titles::kFullOutput.w, output.w), std::max(Titles::kFullOutput.h, output.h)};
	FrameGen::Stage::Plan p;
	if (choice.maker == Maker::None || ReadsGuides(choice)) p.guides = AskFor(choice.maker == Maker::Mako, output);
	if (choice.maker == Maker::None) p.guides->without_hud = {}; // (a calibration looks at the planes alone)
	p.generator.choice      = choice;
	p.generator.program     = choice.maker == Maker::Mako && !local;
	p.generator.output      = output;
	p.generator.without_hud = hud;
	if (choice.maker == Maker::Fsr3) {
		p.generator.fsr3    = Control::ReadFsr3Settings(); // (as the presenter will for the generator)
		const char* kfd_env = std::getenv("KYTY_FRAMEGEN_KFD");
		const bool  kfd_on  = kfd_env == nullptr || kfd_env[0] == '\0' || kfd_env[0] != '0';
		p.generator.kfd     = kfd_on && p.generator.fsr3.dump.dir.empty() &&
		                      emulator_.kfd_fg_available != nullptr && emulator_.kfd_fg_available();
	}
	if (choice.maker == Maker::Mako && !p.generator.program) p.generator.mako = Control::Mako::ReadRuntimeSettings();
	if (hud && Hud::WaysFor(title, {.upscaler_draws = choices_.UpscalesAtLastPass(), .hdr = title_.LastPassIsHdr(), .display_copies = true}).hdr) {
		p.more = Hud::BufferBytes(output); // (HdrHud's copy)
	}
	return p;
}
// The player's rows follow the stage's state. One thread at a time tells, without a lock, and goes on until nothing has changed meanwhile: of two changes at the
// same moment the later one is told last.
void Guides::Tell() {
	if (changes_.fetch_add(1) != 0) return; // (another thread is at it, and looks once more)
	unsigned told = 0;
	do {
		told            = changes_.load();
		const auto rows = Control::FrameGenShortfalls(stage_.Now(), FrameGenName(choices_.Now().framegen), stage_.Trouble());
		Report("framegen", rows.failed);
		Report("framegen_pause", rows.waits);
	} while (!changes_.compare_exchange_strong(told, 0));
}

// ---- A frame's copies ----
Gpu::LateBuffer::Use Guides::ImagesFor(Size output) {
	const bool wanted = ReadsGuides(Chosen()) || title_.Calibrating(); // (by the player's choice, whether it may run now or not)
	return wanted ? stage_.GuidesFor(output) : Gpu::LateBuffer::Use {};
}
void Guides::Emit(Adapters::CapturedFrame& frame, uint32_t slot, unsigned& table, bool compute_ring, Gpu::Words& out) {
	const Adapters::GuideCopy::Needs needs {.title          = title_.Profile(),
	                                        .lines          = Lines(IsMako(choices_.Now().framegen)),
	                                        .depth_inverted = (DepthFlags() & Adapters::kDepthInverted) != 0,
	                                        .luminance      = title_.Calibrating()};
	copy_.Emit(frame, needs, slot, table, compute_ring, out);
}
void Guides::Withdraw(int set, uint64_t frame) {
	images_.sets.Drop(set);
	images_.pictures.Withdraw(frame);
}
void Guides::Complete(int set, bool reached) {
	const bool calibrating = title_.Calibrating(); // (frame generation waits for it: the set is free again when it has been read)
	if (reached && calibrating) {
		if (auto sample = copy_.Sample(set)) title_.Calibration().AddPicture(std::move(*sample));
	}
	if (!reached) {
		images_.sets.Lost(set);
	} else if (calibrating) {
		images_.sets.Drop(set);
	} else {
		images_.sets.Complete(set);
	}
}

bool Guides::Take(uint64_t after, uint64_t want, FrameGen::GuideFrame* out, uint64_t passed) {
	if (images_.Take(after, want, out)) return true;
	if (want == FrameGen::kNoGuides) return false; // (no miss: the flip has none)
	if (misses_()) {
		LogJson("{\"event\":\"framegen_miss\",\"want\":%llu,\"after\":%llu,\"last_boundary\":%llu,\"sets\":[%s]}", static_cast<unsigned long long>(want),
		        static_cast<unsigned long long>(after), static_cast<unsigned long long>(passed), images_.sets.Describe().c_str());
	}
	return false;
}
uint32_t Guides::DepthFlags() const {
	uint32_t   flags    = 0;
	const bool measured = title_.MeasuredFlags(&flags);
	return Adapters::DepthFlags(title_.Profile(), measured ? std::optional(flags) : std::nullopt,
	                            ForPackets() ? std::optional(packet_flags_.load(std::memory_order_relaxed)) : std::nullopt);
}

} // namespace Picture::Run
