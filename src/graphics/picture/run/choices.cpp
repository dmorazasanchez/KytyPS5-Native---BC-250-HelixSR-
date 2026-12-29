#include "graphics/picture/run/choices.h"

#include <atomic>
#include <cstdint>

#include "graphics/picture/base/base.h"
#include "graphics/picture/control/automaticStart.h"
#include "graphics/picture/control/fallbackStore.h"
#include "graphics/picture/control/makoSwitches.h"
#include "graphics/picture/control/optionValues.h"
#include "graphics/picture/control/settings.h"
#include "graphics/picture/control/switches.h"
#include "graphics/picture/run/emulator.h"
#include "graphics/picture/run/title.h"
#include "graphics/picture/titles/renderSize.h"
#include "graphics/picture/titles/resolutionTable.h"
#include "graphics/picture/titles/startPlan.h"
#include "graphics/picture/upscale/helperProcess.h"

namespace Picture::Run {

namespace {
using Control::FrameGenMode;
using Control::FrameGenName;
using Control::UpscalerKind;
using Control::UpscalerName;

// MAKO FG chosen at the start needs no title profile, so it is here before Load, which may never be called.
Control::Choices First(const Control::Switches& switches) {
	namespace MF = Control::Mako;
	Control::Choices c;
	c.despeckle = switches.despeckle.value_or(c.despeckle);
	if (MF::Selected()) c.framegen = MF::DynamicSelected() ? FrameGenMode::MakoDynamic : FrameGenMode::Mako;
	return c;
}
} // namespace

Choices::Choices(Title& title, const Emulator& emulator): title_(title), emulator_(emulator), choices_(First(title.Switches())) {}

Control::Mode Choices::Mode() const {
	const auto fixed = title_.Switches().mode;
	if (fixed != Control::Mode::Off && fixed != Control::Mode::Hlx) return fixed;
	return Now().upscaler == UpscalerKind::Game ? Control::Mode::Off : Control::Mode::Hlx;
}

Control::Start Choices::LoadNow() {
	// (Frame generation can be chosen in the menu before this: MAKO FG needs no profile, and Off none either.)
	auto start = Control::StartWith(Now(), title_.Switches().start,
	                                {.sizing                = title_.Sizing(),
	                                 .written_level         = title_.Written().Now(),
	                                 .dynamic_framegen_only = title_.Profile().framegen.dynamic_only,
	                                 .framegen_chosen       = automatic_.FrameGenChoices() != 0,
	                                 .library_missing       = [this](UpscalerKind up) { return LibraryMissing(up); }});
	Change([&](Control::Choices& c) {
		const auto framegen = c.framegen;
		Control::TakeStart(start, &c);
		if (automatic_.FrameGenChoices() != 0) c.framegen = framegen; // (chosen meanwhile, if only now)
	});
	automatic_.Wait(start, title_.Switches().start.framegen_when_slow);
	if (start.stood_in_for != UpscalerKind::Game) stood_in_for_ = start.stood_in_for;
	if (start.find_best) title_.Table().FindBest();
	if (start.refused_framegen != FrameGenMode::Off) SayOnlyDynamic(start.refused_framegen);
	PassSharpenOn(); // (before the line below: it has the sharpness in use)
	Control::LogStart(start, Now());
	return start;
}
// The size that the loader writes into the game's mode table is one of the choices. Before it is there nothing is chosen: the menu and the status line ask that early,
// the game's passes come later.
void Choices::Load() {
	if (!title_.SizesKnown()) return;
	(void)start_.Get([this] { return LoadNow(); });
}
// A TAA is seen only once the game draws in 3D. Its profile is for this title and version (the run script chose it), so the settings are there from
// the start; nothing is replaced before the pass has been found and checked.
bool Choices::Offered() {
	if (title_.Profile().taa) {
		Load();
		return true;
	}
	return title_.Running() == Title::Code::Profiled;
}
bool Choices::LibraryMissing(UpscalerKind upscaler) const {
	if (Upscale::Of(upscaler).server == Upscale::Server::Inline) {
		return library_missing_[static_cast<size_t>(upscaler)].Get(
		    [&] { return emulator_.qssr.available == nullptr || !emulator_.qssr.available(); });
	}
	return library_missing_[static_cast<size_t>(upscaler)].Get([&] { return Upscale::LibraryMissing(title_.Switches().helper.paths, upscaler); });
}

bool Choices::TakeWritten() {
	const std::scoped_lock lock(written_);
	if (!title_.ReadWritten()) return false;
	const int written = title_.Written().Now(), to = written > 0 ? written : Titles::kNoLevel;
	if (to == Now().level) return false;
	RenderAt(to);
	return true;
}
bool Choices::FollowWritten(int seen) {
	const std::scoped_lock lock(written_);
	if (!title_.Written().Follow(seen)) return false;
	RenderAt(seen);
	return true;
}
void Choices::RenderAt(int level) {
	Change([&](Control::Choices& c) {
		c.level  = level;
		c.preset = level >= 0 ? Titles::PresetOfLevel(level, Control::LevelTarget(c), title_.Sizing()) : Titles::Preset::Dynamic;
	});
}
void Choices::PassSharpenOn() {
	const int          step = emulator_.sharpen_step();
	UpscalerKind       up   = UpscalerKind::Game;
	Change([&](Control::Choices& c) {
		up          = c.upscaler;
		c.sharpness = up != UpscalerKind::Game ? step : -1;
	});
	const bool kyty = up != UpscalerKind::Game;
	emulator_.set_sharpen_step(step, kyty);
	LogJson("{\"event\":\"sharpen\",\"step\":%d,\"to\":\"%s\",\"upscaler\":\"%s\",\"cas\":%d}", step, Control::SharpenTarget(step, kyty),
	        UpscalerName(up), !kyty && step > 0 ? step * 10 : 0);
}
void Choices::SayOnlyDynamic(FrameGenMode asked) {
	Control::ReportFallback("framegen_cadence", FrameGenName(asked), FrameGenName(ModeOf(Of(asked).maker, true)),
	                        "this game supports only the dynamic mode");
}

Control::ChangeFacts Choices::Facts() const {
	return {.sizing = title_.Sizing(), .written_level = title_.Written().Now(), .best_level = title_.Table().BestLevel()};
}
bool Choices::AtLastPassWith(const Control::Settings& s) const {
	return title_.SizedAtStart() && title_.Profile().last_pass && s.level > 0 && !title_.PssrSession();
}
bool Choices::UpscalesAtLastPass() const {
	return AtLastPassWith(Now()) && Upscales();
}
int Choices::LinesWith(const Control::Settings& s) const {
	if (title_.PssrSession()) return Control::TargetLines(s, Titles::kFullLines); // (a packet's output is 4K: Pssr::UpscalerContract)
	if (!AtLastPassWith(s)) return static_cast<int>(Control::TargetSize(s, Output()).h);
	const int lines = Control::TargetLines(s, Titles::kFullLines);
	return lines < static_cast<int>(Titles::LevelSize(s.level).h) ? Titles::kFullLines : lines; // (Upscale::OutputNote::KeptForRender)
}
Control::Sizes Choices::SizesWith(const Control::Settings& s) const {
	const auto level = Titles::LevelSize(s.level);
	return {level.h != 0 ? static_cast<int>(level.h) : Titles::kFullLines, LinesWith(s)};
}
int Choices::PassLines() const {
	const auto seen = LastOutput();
	if (seen == Size {} || seen == Titles::kFullOutput || title_.PssrSession() || AtLastPassWith(Now()) || emulator_.writes_own_target()) return 0;
	return static_cast<int>(seen.h);
}
int Choices::LevelOf(Titles::Preset preset) const {
	const auto now = Now();
	return preset == Titles::Preset::Custom && title_.Sizing().Known() ? now.level : Titles::LevelOfPreset(preset, Control::LevelTarget(now), title_.Sizing());
}
int Choices::RestartForSize() const {
	if (!title_.Profile().start_sizes) return 0;
	return Titles::RestartForSize(title_.Plan().applied, title_.Switches().title.player_preset, Now().upscaler != UpscalerKind::Game);
}
bool Choices::OutputUnused() const {
	const auto now = Now();
	// (each packet of PSSR brings its render size; an engine that takes the output itself writes at it)
	if (now.output_h == 0 || now.level >= 0 || title_.PssrSession() || emulator_.writes_own_target()) return false;
	const auto seen = LastOutput(); // (a game can write that height by itself, and before a frame has come nobody knows)
	return seen != Size {} && static_cast<int>(seen.h) != now.output_h;
}

Size Choices::LastOutput() const {
	const uint32_t o = output_.load(std::memory_order_relaxed);
	return {o >> 16u, o & 0xffffu};
}
Size Choices::Output() const {
	const auto out = LastOutput();
	return out != Size {} ? out : Titles::kFullOutput;
}
Size Choices::Target() const {
	return Control::TargetSize(Now(), Output());
}

} // namespace Picture::Run
