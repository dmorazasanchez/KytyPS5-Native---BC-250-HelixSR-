#include "graphics/picture/run/frames.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "graphics/picture/adapters/capturedFrame.h"
#include "graphics/picture/adapters/composite/handover.h"
#include "graphics/picture/adapters/composite/renderSize.h"
#include "graphics/picture/adapters/frameCommands.h"
#include "graphics/picture/adapters/frameFit.h"
#include "graphics/picture/adapters/pssr/outputSlots.h"
#include "graphics/picture/adapters/pssr/packetCheck.h"
#include "graphics/picture/adapters/taa/adapter.h"
#include "graphics/picture/adapters/taa/rasterTaa.h"
#include "graphics/picture/adapters/taa/run.h"
#include "graphics/picture/adapters/testCopies.h"
#include "graphics/picture/adapters/writerChoice.h"
#include "graphics/picture/base/base.h"
#include "graphics/picture/control/settings.h"
#include "graphics/picture/control/switches.h"
#include "graphics/picture/control/turns.h"
#include "graphics/picture/framegen/generatorChoice.h"
#include "graphics/picture/framegen/stage.h"
#include "graphics/picture/gpu/controlLayout.h"
#include "graphics/picture/gpu/controlPage.h"
#include "graphics/picture/gpu/emit.h"
#include "graphics/picture/gpu/image.h"
#include "graphics/picture/gpu/lateBuffer.h"
#include "graphics/picture/memory/lentMemory.h"
#include "graphics/picture/run/inFlight.h"
#include "graphics/picture/run/title.h"
#include "graphics/picture/titles/renderSize.h"
#include "graphics/picture/titles/startPlan.h"
#include "graphics/picture/upscale/frame.h"
#include "graphics/picture/upscale/imageLayout.h"
#include "graphics/picture/upscale/session.h"
#include "graphics/picture/upscale/sessionState.h"
#include "graphics/picture/upscale/sharedImages.h"

namespace Picture::Run {

namespace {
using namespace Adapters; // (the images by role: kColor ... kDilatedDepth)
using Control::Mode;
using Gpu::kSlots;

unsigned long long Ull(uint64_t v) {
	return v;
}
} // namespace

Frames::Frames(Title& title, Choices& choices, OwnPage& page, Guides& guides, HudPicture& hud, Upscaler& upscaler, const Emulator& emulator,
               std::function<void()> first_packet)
    : title_(title), choices_(choices), page_(page), guides_(guides), hud_(hud), upscaler_(upscaler), emulator_(emulator), first_packet_(std::move(first_packet)),
      packets_(emulator.output_written), flight_(title, choices, upscaler, guides, page, emulator, [this] { return Locked([this] { return flight_.Worker().ImagesUse(); }); }),
      turns_(title.Switches().diagnostics.ab_seconds), dumps_(title.Switches().diagnostics), drs_(title.Switches().drs) {}

bool Frames::OurTurn() {
	return turns_.Ours(MonoSec());
}

// ---- From a frame that a pass or a packet asked for to the work that is put into the game's commands (picture/adapters) ----
AdmissionFacts Frames::AdmissionNow() const {
	AdmissionFacts f;
	f.chosen  = choices_.Upscales();
	f.checked = title_.Verified();
	f.run     = upscaler_.Session().Now();
	// (without its last pass nothing would be upscaled; and which of two a title draws decides how the upscaler is told about colours)
	f.starts_later = choices_.UpscalesAtLastPass() && !title_.LastPassSeen();
	return f;
}
AdmissionFacts Frames::Unchecked() const {
	return {.chosen = true, .checked = true, .run = upscaler_.Session().Now()};
}

// (While none runs there is no history to spoil: a start begins one, Upscaler::SetUp.)
void Frames::NoteMissed(Size render, Size output) {
	if (upscaler_.Session().Running()) missed_.Missed(render, output);
}

FitRules Frames::RulesFor(const Frame& s) const {
	const auto& P = title_.Profile();
	return {.motion_rebuilt   = P.RebuildsMotion(),
	        .motion_in_rgba   = P.TaaIsDraw(),
	        .scene_format     = P.LastPassHasTable() ? title_.LastPassScene().scene_format : 0u,
	        .masks_optional   = P.taa || s.stage == kPssrStage,
	        .output_as_target = upscaler_.Images().output_as_target};
}
FrameFit Frames::FitOf(Frame& s) const {
	SetExtents(s);
	return CheckFit(s, upscaler_.Images().region, RulesFor(s));
}
// Asked once a frame, of a running upscaler. What does not fit is noted: the images may have to grow, or the player to be told.
bool Frames::FitsRunning(Frame& s) {
	const FrameFit fit = FitOf(s);
	if (fit.too_small && upscaler_.Fits()) upscaler_.TooSmallFor(*fit.too_small);
	if (fit.inputs_ok) upscaler_.Fitted();
	return fit.ok;
}

// (without the switch the game's upscaler runs although its picture is replaced, to compare the two)
bool Frames::DropsPasses() const {
	return title_.Switches().game_fsr3.skip && choices_.Upscales();
}
// Whether the upscaler takes this frame: answered at the first of its passes, and kept so that the others agree. Its images are known by then,
// and are looked at here: a pass that was left out does not come back when the last one finds that they do not fit.
bool Frames::Decide(Frame& s) {
	if (s.for_upscaler.value_or(false) && upscaler_.Session().Builds()) s.for_upscaler = false; // (a frame of another size came between its passes)
	if (!s.for_upscaler) {
		AdmissionFacts f = AdmissionNow();
		if (s.refused) f.checked = false; // (it is not what was checked)
		if (Admit(f) == Admission::Takes) {
			f.in_window = s.stage == kLastPassStage || OurTurn(); // (asked at its TAA: LastPassCanTake)
			f.size_fits = s.n.render.w <= upscaler_.Images().region[kColor].w && s.n.render.h <= upscaler_.Images().region[kColor].h;
		}
		const Admission answer = upscaler_.Ask(s, f);
		if (answer == Admission::TooLarge) upscaler_.TooSmallFor(WholeColour(s, upscaler_.Images().region));
		const bool fits = answer == Admission::Takes && FitsRunning(s);
		misfits_.Note(fits || (answer != Admission::Takes && answer != Admission::TooLarge && !s.refused));
		s.for_upscaler = fits && upscaler_.ReadyFor(s);
		// The game's upscaler gets its memory back when it is really wanted, not while a helper restarts for another network.
		if (!*s.for_upscaler && upscaler_.GameMemory().Away() && Upscale::GameUpscales(upscaler_.Session().Now(), f.chosen)) upscaler_.GiveGameMemoryBack();
	}
	if (*s.for_upscaler) upscaler_.Session().NoteUse(); // (its first passes are gone, so it must get to its last)
	return *s.for_upscaler;
}
bool Frames::Takes(Frame& s, Mode mode) {
	if (s.stage == kPssrStage) return mode == Mode::Hlx && upscaler_.Session().Running();
	if (mode == Mode::Off || title_.Calibrating() || !Taa().OutputKnown()) return false;
	if (mode == Mode::Hlx) return Decide(s);
	// (a test mode: its buffer is there for good)
	return upscaler_.Ask(s, Unchecked()) == Admission::Takes && OurTurn();
}

// The game's upscaler has lent its memory, and Kyty's does not take the frame. Nothing would write the output then, and what the game draws
// over it (rain, particles) would pile up for seconds: the scene is stretched into it.
bool Frames::InsertStandIn(const FramePtr& s, const WriterChoice& choice, FrameTables& at, Boundary* out) {
	Decide(*s); // (asks for the memory when the game's upscaler is wanted again)
	out->id            = s->id;
	out->skip_dispatch = choice.drop_pass;
	if (choice.guides) guides_.Emit(*s, at.slot, at.used, at.compute_ring, out->before);
	if (page_.Page().Ready() && CanStretchScene(*s)) {
		const auto& output = s->res[kOutput].t;
		const Size  size   = Gpu::SizeOf(output);
		EmitPlainScale(out->before, at, at.Take(2), s->res[kColor].t, s->n, output, size);
		if (const uint64_t n = told_.stand_ins.fetch_add(1); n % 300 == 0) {
			LogJson("{\"event\":\"stand_in\",\"invocation\":%llu,\"render\":[%u,%u],\"output\":[%u,%u],\"count\":%llu}",
			        Ull(s->id), s->n.render.w, s->n.render.h, size.w, size.h, Ull(n + 1));
		}
	}
	if (choice.guides && s->fg_set >= 0) {
		s->gated = false;
		flight_.Owe(s);
	}
	return true;
}

// Only the copies for frame generation, which are in `out` already: no gate, and the game's pass runs.
bool Frames::InsertGuidesOnly(const FramePtr& s, Boundary* out) {
	if (s->fg_set < 0) return false;
	out->gate     = 0;
	out->gate_ref = 0;
	s->gated      = false;
	if (s->early_guides) { // (they are copied from there)
		upscaler_.UsesImages(Upscale::ImageWork::Frame, s->id);
		upscaler_.Session().NoteUse();
	}
	flight_.Owe(s);
	return true;
}

SceneFilter Frames::FilterOf(const Frame& s) const {
	// The game's TAA would have averaged the scene's single-pixel noise away, which the upscaler keeps as detail: black specks in water, and
	// with 2 also the glints of one or two pixels. 0 keeps every pixel, thin wires and foliage among them.
	if (s.stage != kLastPassStage || !title_.Profile().LastPassHasTable() || handover_.SceneResolved()) return SceneFilter::None;
	const int mode = choices_.Now().despeckle;
	return mode == 0 ? SceneFilter::None : mode == 2 ? SceneFilter::Glints : SceneFilter::Specks;
}
InputPlan Frames::InputsOf(const Frame& s) const {
	const auto& P = title_.Profile();
	if (s.stage == kPssrStage) return {};
	return {.view_depth = P.ViewDepth(), .rebuilt = P.RebuildsMotion() ? &P.taa->rebuilt_motion->encoding : nullptr, .filter = FilterOf(s)};
}
OutputWay Frames::OutputOf(const Frame& s, const FrameFit& fit) const {
	if (s.stage == kPssrStage) return fit.stretched ? OutputWay::Stretch : (s.pssr_pack & Pssr::kPackTonemap) != 0 ? OutputWay::Expand : OutputWay::Copy;
	const auto& P       = title_.Profile();
	const bool          exposed = P.taa && (P.taa->IsDraw() || P.taa->numbers.output_scale.Valid() || title_.AppliesExposure()); // (its TAA applies the exposure)
	return fit.stretched ? (exposed ? OutputWay::StretchTimesExposure : OutputWay::Stretch) : exposed ? OutputWay::TimesExposure : OutputWay::Copy;
}
// The images to the upscaler, and its picture to the game.
void Frames::InsertUpscaling(const FramePtr& s, const WriterChoice& choice, const FrameFit& fit, FrameTables& at, Boundary* out) {
	const bool packet = s->stage == kPssrStage;
	// (after its guides were written: frame generation has missed nothing)
	if (!packet && s->stage != kLastPassStage && missed_.Taken(s->n.render, s->n.output)) s->n.reset = 1;
	std::erase(withdrawn_, s->id);
	if (std::exchange(history_ends_, false)) s->n.reset = 1;
	idle_.Taken();
	choices_.OutputIs({s->dims[kOutput][0], s->dims[kOutput][1]});
	const InputPlan plan = InputsOf(*s);
	if (plan.filter != SceneFilter::None && Gpu::CopyFor(upscaler_.Images().region[kColor].format) == Gpu::ProgramId::Copy4 && told_.filter()) {
		LogJson("{\"event\":\"despeckle\",\"size\":[%u,%u],\"mode\":\"%s\"}", s->dims[kColor][0], s->dims[kColor][1],
		        plan.filter == SceneFilter::Glints ? "glint" : "speck");
	}
	EmitInputs(out->before, at, *s, upscaler_.ImagesForCommands(), plan);
	s->dump = dumps_.Take(s->id);
	if (s->dump >= 0 && upscaler_.Staging().Cpu() != nullptr) {
		EmitDumpCopies(out->before, at.page, at.compute_ring, *s, upscaler_.ImagesForCommands(), upscaler_.Staging().Va(), static_cast<unsigned>(s->dump));
	}
	// Where no pass of the game's writes the output and no picture comes, the frame would show the last one: the scene is scaled instead. That is so for each
	// frame that waits when the player goes back to the game's own upscaler, and for one that the upscaler fails.
	const bool alone = packet || choice.drop_pass, plain = alone && (packet || CanStretchScene(*s)); // (a packet's check has looked at its images)
	if (alone && !plain && told_.no_stand_in()) {
		LogJson("{\"event\":\"no_stand_in\",\"invocation\":%llu,\"formats\":[%u,%u]}", Ull(s->id), Gpu::FormatOf(s->res[kColor].t), Gpu::FormatOf(s->res[kOutput].t));
	}
	if (s->stage == kLastPassStage) { // (its draw reads the upscaler's own image)
		if (plain) EmitLastPassStandIn(out->after, at, *s);
	} else {
		const OutputWay way = OutputOf(*s, fit);
		EmitOutput(out->after, at, *s, upscaler_.ImagesForCommands(), way, plain);
		if (packet) {
			if (way == OutputWay::Expand) packet_outputs_.Compressed(s->id);
			out->retire_id = s->id;
		}
	}
	out->skip_dispatch = choice.drop_pass;
	out->upscaled      = true;
	s->compute_ring    = at.compute_ring;
	upscaler_.UsesImages(Upscale::ImageWork::Frame, s->id);
	flight_.Owe(s);
}
Emulator::QssrFrame Frames::BuildQssrFrame(const Frame& s, const UpscalerImages& imgs, bool compute_ring) const {
	Emulator::QssrFrame qf {};
	auto copy_role = [&](std::array<uint32_t, 8>& dst, unsigned role) {
		const auto& tex = imgs.image[role].Base40() != 0 ? imgs.image[role] : s.res[role].t;
		std::memcpy(dst.data(), tex.fields, sizeof(dst));
	};
	copy_role(qf.color, kColor);
	copy_role(qf.depth, kDepth);
	copy_role(qf.motion, kMotion);
	copy_role(qf.output, kOutput);
	if (s.stage == kPssrStage && !s.pssr_raw_exposure.IsNull()) {
		std::memcpy(qf.exposure.data(), s.pssr_raw_exposure.fields, sizeof(qf.exposure));
		qf.has_exposure = true;
	} else if (s.res[kExposure].present && !s.res[kExposure].t.IsNull()) {
		std::memcpy(qf.exposure.data(), s.res[kExposure].t.fields, sizeof(qf.exposure));
		qf.has_exposure = true;
	}
	Upscale::FrameNumbers n = upscaler_.NumbersOf(s);
	upscaler_.Sharpen(n);
	const uint32_t flags = upscaler_.Flags();
	const bool     rev   = (flags & Upscale::kInverted) != 0;
	const bool     hdr   = (flags & Upscale::kHdr) != 0;
	qf.render_w          = n.render.w;
	qf.render_h          = n.render.h;
	qf.jitter[0]         = n.jitter[0];
	qf.jitter[1]         = n.jitter[1];
	qf.mv_scale[0]       = n.motion_scale[0];
	qf.mv_scale[1]       = n.motion_scale[1];
	qf.pre_exposure      = n.pre_exposure;
	if (s.stage == kPssrStage && s.pssr_range[0] > 0.0f && s.pssr_range[1] > s.pssr_range[0]) {
		qf.near_z = s.pssr_range[0];
		qf.far_z  = s.pssr_range[1];
	} else {
		qf.near_z = rev ? std::min(n.near_plane, n.far_plane) : n.near_plane;
		qf.far_z  = rev ? std::max(n.near_plane, n.far_plane) : n.far_plane;
	}
	qf.sharpness       = n.sharpen != 0 ? n.sharpness : 0.0f;
	qf.reset           = n.reset != 0;
	qf.reverse_depth   = rev;
	qf.auto_exposure   = (flags & Upscale::kAutoExposure) != 0;
	qf.perceptual_srgb = !hdr;
	qf.compute_ring    = compute_ring;
	return qf;
}
void Frames::InsertInline(const FramePtr& s, const WriterChoice& choice, const FrameFit& fit, FrameTables& at, Boundary* out) {
	const bool packet = s->stage == kPssrStage;
	if (!packet && s->stage != kLastPassStage && missed_.Taken(s->n.render, s->n.output)) s->n.reset = 1;
	std::erase(withdrawn_, s->id);
	if (std::exchange(history_ends_, false) || upscaler_.TakeHistoryBegins()) s->n.reset = 1;
	idle_.Taken();
	choices_.OutputIs({s->dims[kOutput][0], s->dims[kOutput][1]});

	out->gate     = 0;
	out->gate_ref = 0;
	s->gated      = false;
	const auto imgs = upscaler_.ImagesForCommands();
	if (EmitInlinePre(out->before, at, *s, imgs, InputsOf(*s))) {
		Gpu::WaitForWrites(out->before, at.compute_ring);
	}
	const Emulator::QssrFrame qf = BuildQssrFrame(*s, imgs, at.compute_ring);
	const bool                ok = emulator_.qssr.emit != nullptr && emulator_.qssr.emit(qf, out->before);
	if (ok) {
		out->upscaled      = true;
		out->skip_dispatch = choice.drop_pass;
		out->reads_images  = s->stage != kLastPassStage;
		if (s->stage != kLastPassStage && imgs.image[kOutput].Base40() != 0) {
			Gpu::WaitForWrites(out->before, at.compute_ring);
			EmitInlinePost(out->before, at, *s, imgs, OutputOf(*s, fit));
		}
		upscaler_.UsesImages(Upscale::ImageWork::Frame, s->id);
		upscaler_.Session().FrameOk();
		upscaler_.Served(*s, upscaler_.InlineOutput(), 0.0f);
		if (s->fg_set >= 0) flight_.Owe(s);
		return;
	}
	// Clean fallback: stretch scene into output so the frame is never blank.
	if (packet || choice.drop_pass) {
		out->skip_dispatch = choice.drop_pass;
		EmitPlainScale(out->before, at, at.Take(2), s->res[kColor].t, s->n, s->res[kOutput].t, {s->dims[kOutput][0], s->dims[kOutput][1]});
	}
	if (s->fg_set >= 0) flight_.Owe(s);
}
void Frames::InsertTestMode(const FramePtr& s, Mode mode, FrameTables& at, Boundary* out) {
	const TestMode test = mode == Mode::Probe ? TestMode::Probe : mode == Mode::Roundtrip ? TestMode::Roundtrip : TestMode::Passthrough;
	s->dump = dumps_.Take(s->id);
	const uint32_t left_out = EmitTestCopies(out->before, out->after, at, *s, upscaler_.Images().region, RulesFor(*s), upscaler_.Staging().Va(), test);
	for (unsigned i = 0; i < kResCount && s->id <= 4; i++) {
		if ((left_out >> i & 1u) != 0) {
			LogJson("{\"event\":\"skip_resource\",\"invocation\":%llu,\"name\":\"%s\"}", Ull(s->id), kNames[i]);
		}
	}
	flight_.Owe(s);
}

// A frame gets its writer and its work. The lock is held from the question until the frame is owed: a stop of the upscaler asks under the same lock
// whether a frame is owed. `reader`: the pass that the work goes before is not the one that is replaced, it reads its result. False: nothing is inserted.
bool Frames::Insert(const FramePtr& s, bool compute_ring, bool reader, Boundary* out) {
	const Mode mode   = choices_.Mode();
	const bool packet = s->stage == kPssrStage;
	WriterFacts f;
	f.way                = packet ? Way::Packet : s->stage == kLastPassStage ? Way::LastPass : Way::InPlace;
	const auto images    = (packet ? guides_.ForPackets() : title_.Verified() && !s->refused) ? guides_.ImagesFor(s->n.output) : Gpu::LateBuffer::Use {}; // (until the copies are written)
	f.guides             = images && page_.Page().Ready();
	f.takes              = Takes(*s, mode);
	f.fits               = f.takes; // (looked at below: there are images to compare with only then)
	f.pass_has_no_memory = upscaler_.GameMemory().Away();
	f.passes_dropped     = s->passes_dropped;
	f.pass_must_run      = reader || !(title_.Profile().TaaIsDraw() || DropsPasses()); // (the comparison is not offered for a TAA that is a draw)
	WriterChoice choice  = ChooseWriter(f);
	FrameTables  at {page_.Page(), static_cast<uint32_t>(s->id % kSlots), compute_ring};
	SetExtents(*s); // (before anything is copied from the frame, for whoever writes it)
	if (f.way == Way::InPlace && !f.takes) NoteMissed(s->n.render, s->n.output);
	if (packet && choice.writer != Writer::Upscaler) return false; // (TakePacket scales it plainly)
	if (choice.writer == Writer::PlainScale) return InsertStandIn(s, choice, at, out);
	if (choice.writer != Writer::Upscaler && !choice.guides) return false;

	FrameFit fit;
	if (f.takes && mode == Mode::Hlx) {
		fit    = FitOf(*s);
		f.fits = fit.ok; // (Decide has asked the same for a frame of passes; for a packet nobody has)
		choice = ChooseWriter(f);
		if (packet && choice.writer != Writer::Upscaler) return false;
	}
	out->id       = s->id;
	out->gate     = reinterpret_cast<uint64_t>(&flight_.Worker().GateWords()[at.slot]);
	out->gate_ref = static_cast<uint32_t>(s->id);
	if (choice.guides) guides_.Emit(*s, at.slot, at.used, compute_ring, out->before);
	if (choice.writer != Writer::Upscaler) return InsertGuidesOnly(s, out);
	if (mode == Mode::Hlx && upscaler_.IsInline()) {
		InsertInline(s, choice, fit, at, out);
	} else if (mode == Mode::Hlx) {
		InsertUpscaling(s, choice, fit, at, out);
	} else {
		InsertTestMode(s, mode, at, out);
	}
	return true;
}

// ---- A TAA whose result a last pass shows (picture/adapters/composite): the scene is handed on, the upscaler works at the last pass ----
// The game renders at another size than the upscaler was made for: it starts again at that one, and the game's TAA stays meanwhile.
void Frames::FollowRenderSize(Size render, bool whole) {
	const int          seen = Titles::LevelOfSize(render);
	std::optional<int> to;
	const char*        event = "rr_composite_follow";
	int                from  = 0;
	if (auto& written = title_.Written(); written.TwoModes()) {
		from = written.Now();
		if (choices_.FollowWritten(seen)) to = seen;
	} else if (title_.FollowsSize() && title_.Verified()) {
		const auto now = choices_.Now();
		event          = "composite_follow_live";
		from           = now.level;
		to             = render_size_.Live(seen, from, whole);
		if (to) choices_.RenderAt(*to);
	}
	if (!to) return;
	if (upscaler_.Session().Running()) upscaler_.AskStop();
	LogJson("{\"event\":\"%s\",\"from\":%d,\"to\":%d,\"render\":[%u,%u]}", event, from, *to, render.w, render.h);
}
// The last frame showed the last pass that the running upscaler was not made for (the game has gone from SDR to HDR, or back). This one will too, so the game's
// TAA stays. When that lasts the upscaler goes; the next start reads the colours anew (Upscaler::CreateFlags).
bool Frames::OtherLastPass() {
	if (!other_pass_.LastFrame() || !upscaler_.Session().Running()) return false;
	if (other_pass_.Lasting()) {
		other_pass_.Forget();
		upscaler_.AskStop();
		LogJson("{\"event\":\"composite_variant_restart\",\"pass\":\"%s\"}", title_.LastPassIsHdr() ? "hdr" : "sdr");
	}
	return true;
}
// Whether the last pass will be able to give this frame to the upscaler: a TAA that is dropped for nothing shows a jittering scene.
bool Frames::LastPassCanTake(const Frame& s) {
	if (OtherLastPass()) return false;
	if (other_pass_.Missing()) { // (a menu without it, or a pass that the profile does not know: the game's TAA stays until one is drawn again)
		if (told_.last_pass_missing()) LogJson("{\"event\":\"last_pass_missing\",\"invocation\":%llu}", Ull(s.id));
		return false;
	}
	const auto& output = s.res[kOutput].t;
	const Size  render = s.n.render;
	const bool  whole  = render == Gpu::SizeOf(output); // (the TAA scales nothing itself)
	FollowRenderSize(render, whole);
	const auto level = Titles::LevelSize(choices_.Now().level);
	const bool ours  = render == level;
	auto       run   = AdmissionNow();
	if (ours && whole && Admit(run) == Admission::Takes) run.in_window = OurTurn(); // (the frame keeps the answer: Decide)
	if (ours && whole && upscaler_.Ask(s, run) == Admission::Takes) {
		render_size_.EndRefusals();
		return upscaler_.ReadyFor(s);
	}
	if (ours || !title_.Verified()) {
		render_size_.EndRefusals();
		return false;
	}
	if (told_.render_size()) {
		LogJson("{\"event\":\"composite_route_waits\",\"why\":\"render size is not the preset's\",\"render\":[%u,%u],\"preset\":[%u,%u]}", render.w, render.h,
		        level.w, level.h);
	}
	render_size_.Refused(render);
	return false;
}
// Depth, motion and the mask into the upscaler's images now.
Composite::Copies Frames::EarlyCopies(const Frame& s, const FrameTables& at, Boundary* out) {
	const bool want_mask = title_.ExactInputs() != nullptr && upscaler_.Images().image[kReactive].Base40() != 0;
	const auto copies = title_.Switches().taa.early_guides ? Composite::PossibleCopies(s, upscaler_.Images().region, want_mask) : Composite::Copies {};
	if (!copies.guides) return copies;
	EmitEarlyGuides(out->before, at, s, upscaler_.ImagesForCommands(), InputsOf(s));
	if (copies.mask) EmitEarlyMask(out->before, at, s, upscaler_.ImagesForCommands());
	out->early_copies = s.id; // (no gate shows that these copies are under way)
	upscaler_.UsesImages(Upscale::ImageWork::EarlyCopies, s.id);
	upscaler_.Session().NoteUse();
	if (told_.early_copies()) {
		LogJson("{\"event\":\"early_guides\",\"invocation\":%llu,\"render\":[%u,%u]}", Ull(s.id), s.n.render.w, s.n.render.h);
	}
	return copies;
}
// At the TAA. The game's later passes work at the render size, so nothing is upscaled here: the TAA's place is taken by a copy of the scene
// with its exposure, or the TAA stays when a later pass needs what it writes. The effects do, where the profile knows the pass that puts them and the scene together. The answer: whether there is work in `out`; none where the last pass will not
// get this frame, for the upscaler waits, starts or stops, or does not take it: then the game's TAA runs and its last pass shows the game's own scene.
std::optional<bool> Frames::HandOver(const std::shared_ptr<const Frame>& taa, bool compute_ring, Boundary* out, WrittenNow written) {
	const Frame&         s = *taa;
	const LastPassChange change(*this, written);
	// (the strict rules want exact copies, made in the order of the graphics ring, where the last pass is)
	const bool  strict = title_.ExactInputs() != nullptr;
	WriterFacts f;
	f.way                     = Way::HandOver;
	f.takes                   = LastPassCanTake(s);
	f.fits                    = f.takes && (!strict || (!compute_ring && title_.Switches().taa.early_guides && Composite::ExactCopies(s, upscaler_.Images().region)));
	const uint32_t rank       = title_.Switches().taa.glint_rank; // (before the game's bloom spreads single bright pixels)
	const bool     asked_for  = KeepTaa().NextFrame() || s.keep_taa;
	// (the filter needs a copy of the scene, and that is made in the TAA's place)
	const bool     effects    = rank == 0 && !compute_ring && title_.Switches().taa.steady_effects && title_.Profile().last_pass->effects.shader != 0;
	const auto     raw        = effects && f.fits ? Composite::RawSceneOf(s, upscaler_.Images().region) : Composite::RawScene::None;
	f.game_resolves           = f.fits && (asked_for || effects);
	const WriterChoice choice = ChooseWriter(f);
	hud_.LastPassShows(choice.writer == Writer::LaterPass);
	if (choice.writer != Writer::LaterPass) return std::nullopt;
	const FrameTables at {page_.Page(), static_cast<uint32_t>(s.id % kSlots), compute_ring};
	handover_.Arm(taa, EarlyCopies(s, at, out), !choice.drop_pass);
	if (effects && raw == Composite::RawScene::None && told_.effects_refused()) LogJson("{\"event\":\"effects_pass_refused\",\"why\":\"the raw scene has another size, format or exposure\"}");
	if (raw == Composite::RawScene::AsItIs && !asked_for) handover_.OfferRawScene(s.res[kColor].t);
	if (raw == Composite::RawScene::Exposed && !asked_for) {
		const auto images = upscaler_.ImagesForCommands();
		EmitExposedScene(out->before, at, s, images);
		out->early_copies = s.id; // (as for depth and motion)
		upscaler_.UsesImages(Upscale::ImageWork::EarlyCopies, s.id);
		upscaler_.Session().NoteUse();
		handover_.OfferRawScene(images.image[kColor]);
		return true; // (the TAA runs: no copy in its place)
	}
	Gpu::Words copy;
	EmitSceneCopy(copy, at, s, rank); // (its table is written in any case: without the dispatch nothing reads it)
	if (!choice.drop_pass) return !out->before.empty();
	if (rank != 0 && told_.glints()) {
		LogJson("{\"event\":\"glint_filter\",\"rank\":%u,\"render\":[%u,%u]}", rank, s.n.render.w, s.n.render.h);
	}
	out->before.insert(out->before.end(), copy.begin(), copy.end());
	out->skip_dispatch = true;
	return true;
}

// A TAA whose frame the last pass does not get is one in place, as with the game's own upscaler chosen: frame generation takes its depth and motion here. The frame
// is counted here too, for no last pass will.
bool Frames::InsertGuidesAtTaa(const FramePtr& s, bool compute_ring, Boundary* out, WrittenNow written) {
	const auto images = title_.Verified() && !s->refused ? guides_.ImagesFor(s->n.output) : Gpu::LateBuffer::Use {}; // (until the copies are written)
	if (!ChooseWriter({.way = Way::InPlace, .guides = images && page_.Page().Ready()}).guides) return false;
	s->id            = sequence_ + 1;
	s->for_last_pass = false;
	SetExtents(*s);
	FrameTables at {page_.Page(), static_cast<uint32_t>(s->id % kSlots), compute_ring};
	guides_.Emit(*s, at.slot, at.used, compute_ring, out->before);
	if (!InsertGuidesOnly(s, out)) return false;
	out->id = sequence_ = s->id;
	if (written) written->frames.back().id = s->id; // (Claim's)
	return true;
}

// The frame that waits for this packet and shader.
Frames::FramePtr Frames::Claim(uint64_t packet, uint64_t shader, WrittenNow written) {
	const auto it = std::find_if(pending_.begin(), pending_.end(), [&](const auto& s) { return s->packet == packet && s->shader == shader; });
	if (it == pending_.end()) return nullptr;
	auto s = *it;
	pending_.erase(it);
	FramesWait();
	s->again = false;
	if (written) written->frames.push_back({.id = s->for_last_pass ? 0 : s->id, .before = std::make_shared<Frame>(*s)});
	if (s->job_packets[0] != 0) calls_.fetch_add(1, std::memory_order_release);
	return s;
}
bool Frames::Take(uint64_t packet, uint64_t shader, bool compute_ring, bool reader, Boundary* out, WrittenNow written) {
	if (!waits_.load(std::memory_order_acquire) || !choices_.Offered()) return false;
	const QuietLock lock(mutex_);
	const auto      s = Claim(packet, shader, written);
	if (s == nullptr) return false;
	emulator_.picture_made(*s);
	if (s->for_last_pass) {
		const auto handed_over = HandOver(s, compute_ring, out, written);
		return handed_over ? *handed_over : InsertGuidesAtTaa(s, compute_ring, out, written);
	}
	return Insert(s, compute_ring, reader, out);
}

uint64_t Frames::StallStampAt(uint64_t id, unsigned which) const {
	if (!title_.Switches().diagnostics.stall || !page_.Page().Ready()) return 0;
	return page_.Page().Va() + Gpu::Get(Gpu::SetId::Stamps).at + (id % kSlots) * 16u + which * 8u;
}

bool Frames::SkipDispatch(uint64_t packet, WrittenNow written) {
	if (!waits_.load(std::memory_order_acquire) || (!DropsPasses() && !upscaler_.GameMemory().Away())) return false;
	const QuietLock lock(mutex_);
	const auto drops = [](Frame& s) { return s.passes_dropped = true; };
	// A TAA whose result a later pass converts: the upscaler takes that pass's place, and then nobody reads what the TAA itself writes.
	if (title_.Profile().taa && title_.Profile().taa->converter && consumer_taa_ != nullptr && consumer_taa_->packet == packet) {
		return DropsPasses() && !title_.Calibrating() && Decide(*consumer_taa_) && drops(*consumer_taa_);
	}
	for (auto& s: pending_) {
		if (std::find(s->job_packets.begin(), s->job_packets.begin() + 3, packet) == s->job_packets.begin() + 3) continue; // (the last one: TakeBoundary)
		if (DropsPasses() && Decide(*s)) return drops(*s);
		if (!upscaler_.GameMemory().Away()) return false;
		if (!s->for_upscaler) Decide(*s); // (asks for the memory when the game's upscaler is wanted again)
		return drops(*s);               // no pass of it may run without
	}
	return IsStray(packet, written) && upscaler_.GameMemory().Away();
}

bool Frames::TakeBoundary(uint64_t packet, uint64_t shader, bool compute_ring, Boundary* out, WrittenNow written) {
	return Take(packet, shader, compute_ring, title_.Profile().TaaIsDraw(), out, written);
}

// A TAA that is a draw: replaced at the draw itself, once the pass that reads its result has shown how it reads it.
bool Frames::TakeRasterBoundary(uint64_t packet, uint64_t ps, const uint32_t* ud, uint32_t have, uint64_t output, uint64_t history, Size size, Boundary* out,
                                WrittenNow written) {
	const auto run = upscaler_.Session().Now(); // (a stop is no reason to refuse: frame generation still gets this frame's guides)
	if (!IsDrawnTaa(ps) || !choices_.Upscales() || !title_.Verified() || !Upscale::IsUp(run) || run.failed != Upscale::FailedAt::None || (have & 0xffffu) != 0xffffu) {
		return false;
	}
	const auto kept  = Taa::WrittenHistory(ud, have, title_.Profile().taa->draw_history, history, size);
	const auto shown = kept ? Taa().Raster().CanReplace(output, size, *kept) : std::nullopt;
	if (!shown) return false;
	uint32_t reader_ud[16] {};
	std::memcpy(reader_ud, shown->result.fields, sizeof(shown->result.fields));
	TaaDispatch({.packet = packet, .shader = shown->reader, .ud = reader_ud, .have = 0xffu, .compute_ring = false}, written);
	if (!Take(packet, shown->reader, false, false, out, written)) return false;
	out->skip_dispatch = out->gate != 0; // (only the upscaler replaces a draw: without a gate the draw runs, over what was put before it)
	if (out->skip_dispatch && told_.replaced_draws.fetch_add(1) % 600 == 0) {
		LogJson("{\"event\":\"raster_taa_replaced\",\"invocation\":%llu}", Ull(out->id));
	}
	return true;
}

// ---- Whether the upscaler has anything to do ----
void Frames::FlipPassed() {
	const bool runs = upscaler_.Session().Running();
	if (runs || (choices_.Upscales() && title_.Verified() && upscaler_.Session().Off())) {
		idle_.Flip(MonoSec(), runs);
	} else {
		idle_.Taken();
	}
}
IdleTime::Answer Frames::Idle() const { // (a comparison leaves it without frames for as long as it says)
	return title_.Switches().diagnostics.ab_seconds > 0 ? IdleTime::Answer {} : idle_.Now(MonoSec());
}

// ---- What frame generation is told ----
bool Frames::InputUnusable() { // (a check that gave up can still pass later)
	return (title_.Check().GaveUp() && !title_.Verified()) || (JitterRefused() && !title_.Calibrating());
}
bool Frames::UpscalerAhead(const Upscale::Machine& run) {
	const bool busy = Upscale::Busy(run, choices_.Upscales()); // (a start that failed is over)
	if (!busy || !Upscale::MayStart(run)) return busy;
	// Still to be asked for. Not one that cannot come here, or not in this scene: frame generation would wait for it for ever.
	if (title_.PssrSession()) return guides_.Chosen().maker == FrameGen::Maker::None || guides_.ForPackets(); // (Pssr::Reason::Settings)
	return !InputUnusable() && !(title_.OnlySdrIsKnown() && title_.WasToldHdr()) && 
	       !(choices_.UpscalesAtLastPass() && (render_size_.RefusedSize() != Size {} || no_last_pass_.load(std::memory_order_relaxed)));
}

FrameGen::Stage::Facts Frames::StageFacts() {
	const auto run = upscaler_.Session().Now(); // (one look for both: the end of its wait does not slip in between)
	const bool ahead = UpscalerAhead(run);
	return {.upscaler_ahead = ahead, .upscaler_soon = upscaler_.ComesSoon(run), .upscaler_takes = ahead && upscaler_.TakesRoom(run), .measuring = title_.Calibrating(), .unusable = !title_.PssrSession() && InputUnusable()};
}

} // namespace Picture::Run
