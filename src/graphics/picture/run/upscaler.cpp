#include "graphics/picture/run/upscaler.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <thread>
#include <utility>

#include "graphics/picture/adapters/capturedFrame.h"
#include "graphics/picture/adapters/composite/lastPassDraw.h"
#include "graphics/picture/adapters/frameFit.h"
#include "graphics/picture/adapters/writerChoice.h"
#include "graphics/picture/base/base.h"
#include "graphics/picture/control/fsr31Settings.h"
#include "graphics/picture/control/optionCosts.h"
#include "graphics/picture/control/settings.h"
#include "graphics/picture/control/switches.h"
#include "graphics/picture/framegen/stage.h"
#include "graphics/picture/gpu/image.h"
#include "graphics/picture/gpu/kfd.h"
#include "graphics/picture/memory/lentMemory.h"
#include "graphics/picture/memory/order.h"
#include "graphics/picture/memory/pressure.h"
#include "graphics/picture/memory/room.h"
#include "graphics/picture/memory/systemMemory.h"
#include "graphics/picture/titles/renderSize.h"
#include "graphics/picture/upscale/convention.h"
#include "graphics/picture/upscale/fsr31/server.h"
#include "graphics/picture/upscale/helperProcess.h"
#include "graphics/picture/upscale/imageLayout.h"
#include "graphics/picture/upscale/session.h"
#include "graphics/picture/upscale/sessionState.h"
#include "graphics/picture/upscale/sharedImages.h"
#include "graphics/picture/upscale/upscalers.h"
#include "graphics/picture/upscale/usableNumbers.h"
#include "graphics/picture/upscale/wire.h"

namespace Picture::Run {

namespace {
using namespace Adapters; // (the images by role: kColor ... kDilatedDepth)
using Control::UpscalerKind;
using Control::UpscalerName;
using Composite::LastPass;

constexpr unsigned kWireOrder[] = {kColor, kDepth, kMotion, kReactive, kComposition, kOutput}; // (Wire::Region's)
static_assert(std::size(kWireOrder) == Upscale::Wire::kRegions);

Upscale::Role RoleOf(unsigned res) { // (kExposure has none: no image of it is made)
	return static_cast<Upscale::Role>(res < kExposure ? res : res - 1u);
}
static_assert(kDepth == 1 && kMotion == 2 && kExposure == 3 && kReactive == 4 && kOutput == 6 && kDilatedDepth == 8);
} // namespace

const Upscaler::Layout Upscaler::kNoLayout {};

// (KYTY_HLX_PRERECORD and the two that build on it are dmorazasanchez's: upscale/wire.h. A stopped helper's images stay until the GPU has passed their last
// reader, but with KYTY_HLX_DEFER_FREE=0.)
Upscaler::Upscaler(Title& title, Choices& choices, Guides& guides, OwnPage& page, const Emulator& emulator, std::function<void()> wake_worker)
    : title_(title), choices_(choices), guides_(guides), page_(page), emulator_(emulator),
      pipelining_ {.prerecord     = title.Switches().helper.prerecord,
                   .early_start   = title.Switches().helper.early_start, // (what it starts early is a prerecorded job)
                   .early_release = title.Switches().helper.early_release},
      images_(page.Page(), {Gpu::ImportImage, Gpu::FreeImported}, title.Switches().helper.defer_free),
      fsr31_(Upscale::Fsr31::Serve, Control::ReadFsr31Settings()), tier_(title.Switches().helper.paths),
      session_({.paths       = title.Switches().helper.paths,
                .tier        = tier_,
                .images      = images_,
                .fsr31_start = [this] { return fsr31_.Start(); },
                .fsr31_join  = [this](double seconds) { return fsr31_.Join(seconds); },
                .network_new = [this] { BeginHistory(); },
                .images_gone = [this] { ImagesGone(); },
                .memory_back = [this](long mib, bool short_of_memory) { BroughtBack(mib, short_of_memory); },
                .wake_worker = std::move(wake_worker),
                .looks_for_room = title.Switches().helper.room_guard},
               pipelining_),
      fit_(title.Switches().helper.fit_images), game_memory_(emulator.lend) {
	staging_.Keep(); // (nothing here knows when the GPU has read it for the last time)
}

// What the present choice starts. Game: the game's own upscaler, or a diagnostic mode.
Upscale::Kind Upscaler::Chosen() const {
	return choices_.Upscales() ? choices_.Now().upscaler : Upscale::Kind::Game;
}
Admission Upscaler::Ask(const CapturedFrame& frame, const AdmissionFacts& facts) {
	const Admission answer = Admit(facts);
	// (on a thread of its own: an allocation on the translator could wait behind GPU work that waits for the commands it still owes)
	if (answer == Admission::Starts) {
		(void)session_.Start([this] { return Chosen(); }, [this, copy = frame] {
			if (choices_.Upscales()) WatchFrom(copy); // (a diagnostic mode takes none of the memory that this is about)
			return MakeRoom(copy) && SetUp(copy);
		});
	}
	return answer;
}
bool Upscaler::ReadyFor(const CapturedFrame& frame) {
	const auto built = session_.BuiltFor();
	if (!built) return true;
	const Upscale::FrameNumbers n = TrialOf(frame);
	const Upscale::NetworkSize  size {n.render, n.output};
	if (size == *built) {
		sizes_.Taken();
		return true;
	}
	if (sizes_.Due(size, MonoSec())) session_.AskBuild(n);
	return false;
}
void Upscaler::TooSmallFor(const FrameFit::TooSmall& frame) {
	if (Upscale::StopAhead(session_.Now())) return;
	if (fit_.Missed(frame.output, frame.need, frame.have)) AskStop(); // (between frames; the next invocation sets it up with the new needs)
}

// ---- The start, on its own thread ----
// What the network is told of the frames it will get. `packet_flags`: a PSSR packet's own conventions (Pssr::UpscalerFlags); 0 on the other routes.
uint32_t Upscaler::CreateFlags(uint32_t packet_flags) {
	// HDR, depth inverted, infinite far, dynamic resolution. No auto exposure: the title's FSR3 reads its default exposure
	// (FidelityFX's 1x1 R32G32 "DefaultExposure", 0 = exposure 1) with the title's own pre-exposure.
	// (HDR, inverted and infinite depth are not verified from the title's context flags.)
	uint32_t    flags = 0x1u | 0x8u | 0x10u | 0x40u;
	const auto& taa   = title_.Profile().taa;
	if (taa && taa->creation_flags != 0) flags = taa->creation_flags; // (the TAA title's depth / HDR conventions)
	title_.MeasuredFlags(&flags); // (a calibrated static TAA: its measured depth convention)
	last_pass_.store(title_.LastPassIsHdr() ? LastPass::Hdr : LastPass::Sdr);
	const bool display_colours = title_.LastPassScene().display_colours && choices_.UpscalesAtLastPass();
	if (display_colours && title_.ExactInputs() != nullptr) {
		// The display-referred scene is gamma-encoded; FidelityFX's LDR default is linear. FSR 4 (HLX FSR 4
		// and Full) gets the perceptual-colour flag: PPSA38500's calibrated 0x79 becomes 0x158. DLSS (its LDR mode expects
		// encoded colour already) and FSR 3.1.4 (Kyty) get 0x58, as without the switch. (David's 68c0ce0f5.)
		flags = Upscale::DisplayFlags(flags, Upscale::Of(session_.Now().kind).told_encoded);
	} else if (display_colours) {
		flags &= ~(0x1u | 0x20u); // (display-referred scene: no HDR, no auto exposure)
	}
	if (const auto& wanted = title_.Switches().helper.flags) flags = *wanted;
	if (packet_flags != 0) flags = packet_flags;
	flags_.store(flags, std::memory_order_release);
	return flags;
}
// What the images for a PSSR packet are to hold: the packet's render size; on a base-console entry whose title sets its own render size
// frame by frame (loader/pssrUnlock.h DynamicInputs, PPSA07631), at least the largest size its dynamic resolution allows
// now, so the size can change without a new layout (as the TAA route lays out for dynamic resolution).
Size Upscaler::PacketRender(const CapturedFrame& s) const {
	const Size largest = emulator_.pssr_session().own_render_size ? emulator_.pssr_largest_render() : Size {};
	return {std::max(s.n.render.w, largest.w), std::max(s.n.render.h, largest.h)};
}
// What the layout of the shared images depends on, for the invocation that starts the upscaler.
Upscale::LayoutFacts Upscaler::FactsOf(const CapturedFrame& s) const {
	const auto&          title = title_.Profile();
	Upscale::LayoutFacts f;
	for (unsigned i = 0; i < kResCount; i++) {
		if (i == kExposure) continue;
		const auto& r  = s.res[i];
		auto&       to = f.source[static_cast<size_t>(RoleOf(i))];
		to.extent      = Gpu::SizeOf(r.t);
		to.format      = static_cast<uint32_t>(r.t.Format());
		to.present     = r.present;
		// (a velocity that mv_ue4.s converts is read through its own T#: its format was checked at the capture)
		to.usable = r.present && (title.RebuildsMotion() && i == kMotion ? Gpu::Plain2DShape(r.t) : Gpu::Plain2D(r.t));
	}
	f.output       = s.n.output;
	f.upscales     = choices_.Upscales();
	f.output_lines = static_cast<uint32_t>(Control::TargetLines(choices_.Now(), Titles::kFullLines)); // (2160: all of the output, whatever that is)
	if (const auto level = Titles::LevelSize(choices_.Now().level); level.w != 0 && (f.output == Titles::kFullOutput || title_.SizedAtStart())) {
		f.fixed_render = level;
	}
	f.target = choices_.Target();
	f.packet = s.stage == kPssrStage;
	if (f.packet) {
		f.packet_render       = PacketRender(s);
		f.packet_keeps_output = title_.Switches().pssr.tonemap;
	}
	f.taa              = title.taa.has_value();
	f.own_reactive     = title_.ExactInputs() != nullptr;
	f.motion_two       = title.TaaIsDraw();
	f.motion_rebuilt   = title.RebuildsMotion();
	f.before_last_pass = choices_.UpscalesAtLastPass();
	return f;
}
void Upscaler::LogLayout(const Upscale::LayoutFacts& facts, const Upscale::Fit& fit, const Upscale::ImageLayout& layout) {
	using Note         = Upscale::OutputNote;
	const auto &colour = layout_.region[kColor], &output = layout_.region[kOutput];
	if (facts.packet && layout.note == Note::Scaled) {
		LogJson("{\"event\":\"pssr_upscale_to\",\"size\":[%u,%u],\"render_max\":[%u,%u]}", output.w, output.h, colour.w, colour.h);
	} else if (facts.packet && layout.note != Note::None) {
		LogJson("{\"event\":\"hlx_output_kept\",\"route\":\"pssr\",\"why\":\"%s\",\"render_max_h\":%u,\"output_h\":%u}",
		        layout.note == Note::KeptForBridge ? "tonemap bridge" : "render above output", colour.h, facts.output_lines);
	} else if (layout.note == Note::KeptForRender && !output_kept_told_.exchange(true)) {
		LogJson("{\"event\":\"hlx_output_kept\",\"why\":\"render above output\",\"render\":[%u,%u],\"output_h\":%u}", facts.fixed_render.w,
		        facts.fixed_render.h, facts.output_lines);
	}
	if (fit.on) {
		LogJson("{\"event\":\"upscaler_fit\",\"bytes\":%llu,\"bytes_without\":%llu,\"saved_mib\":%.1f,\"color\":[%u,%u],\"output\":[%u,%u],"
		        "\"output_from_extent\":%d,\"grows\":%d}",
		        static_cast<unsigned long long>(layout.bytes), static_cast<unsigned long long>(layout.bytes_unfitted),
		        (static_cast<double>(layout.bytes_unfitted) - static_cast<double>(layout.bytes)) / 1048576.0, colour.w, colour.h, output.w, output.h,
		        layout.output_as_target ? 1 : 0, fit_.Grows());
	}
}

// What is counted is what will be laid out (SetUp), for this frame's images and output.
Upscaler::Lines Upscaler::LinesFor(const CapturedFrame& s) const {
	const auto layout = Upscale::Plan(FactsOf(s), fit_.Need());
	return {.render = static_cast<int>(layout.At(Upscale::Role::Colour).h), .output = static_cast<int>(layout.At(Upscale::Role::Output).h)};
}
// Before anything is allocated: the title's own FSR3 gives its memory back first, and a start that would not fit even then does not happen (the title's
// own upscaler goes on, untouched).
bool Upscaler::MakeRoom(const CapturedFrame& s) {
	if (!choices_.Upscales()) return true;
	const auto up       = choices_.Now().upscaler;
	const bool packet   = s.stage == kPssrStage;
	const bool own_fsr3 = !title_.Profile().taa && !packet;
	if (own_fsr3 && title_.Switches().game_fsr3.lend_memory) { // (its images are located some 60 frames after the check that lets a start happen)
		const double until = MonoSec() + 5.0;
		while (!game_memory_.Located() && MonoSec() < until) std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	const auto [render_h, output_h] = LinesFor(s);
	const auto fits = [&, r = render_h, o = output_h](long frames) { return RoomFor(up, r, o, game_memory_.MiB() + frames) == Memory::Room::Fits; };
	// Frame generation gives way (memory/order.h), unless even that is not enough. It takes the presenter's next flip and those until the GPU is done with the
	// guides; a game that does not flip meanwhile is not waited for longer than that.
	const auto& stage = guides_.Stage();
	if (stage.Holds() && !fits(stage.HeldMiB())) {
		session_.RefuseForMemory();
		return false;
	}
	takes_.store(session_.Now().generation, std::memory_order_release);
	for (int i = 0; i < 150 && !Memory::MayTake(Memory::Stage::Upscaler, {.framegen_holds = stage.Holds()}); i++) {
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	if (!fits(0)) {
		session_.RefuseForMemory();
		return false;
	}
	holds_mib_.store(std::max(0L, NeedMiB(up, render_h, output_h)));
	counted_ = {up, Control::UpscalerNeedMiB(up, render_h, output_h, fit_.On())};
	game_memory_.Give();
	return true;
}
Upscale::FrameNumbers Upscaler::NumbersOf(const CapturedFrame& s) const {
	const auto&           out = layout_.region[kOutput];
	Upscale::FrameNumbers n   = s.n;
	n.render                  = {s.dims[kColor][0], s.dims[kColor][1]};
	n.output                  = {std::min(s.dims[kOutput][0], out.w), std::min(s.dims[kOutput][1], out.h)}; // (the output resolution setting)
	return n;
}
void Upscaler::Sharpen(Upscale::FrameNumbers& n) const {
	const int sharp = choices_.Now().sharpness;
	if (sharp < 0) return; // (a TAA title passes none)
	n.sharpen   = sharp > 0 ? 1u : 0u;
	n.sharpness = static_cast<float>(sharp) / 10.0f;
}
// For a trial: this frame's numbers, as the server will get the first real one's.
Upscale::FrameNumbers Upscaler::TrialOf(CapturedFrame s) const {
	SetExtents(s);
	Upscale::FrameNumbers n = NumbersOf(s);
	if (choices_.UpscalesAtLastPass()) n.output = {layout_.region[kOutput].w, layout_.region[kOutput].h}; // (its TAA's output is as small as the scene)
	n.reset = 1u;
	Sharpen(n);
	(void)Upscale::UsableNumbers().Mend(n);
	return n;
}
bool Upscaler::SetUpInline(const CapturedFrame& s, const Upscale::LayoutFacts& facts, const Upscale::ImageLayout& layout) {
	if (emulator_.qssr.start == nullptr) return false;
	(void)CreateFlags(facts.packet ? s.pssr_flags : 0u);
	const auto&    color_p      = layout.At(Upscale::Role::Colour);
	const auto&    depth_p      = layout.At(Upscale::Role::Depth);
	const auto&    motion_p     = layout.At(Upscale::Role::Motion);
	const auto&    out_p        = layout.At(Upscale::Role::Output);
	const auto&    P            = title_.Profile();
	const bool     taa_route    = !facts.packet;
	const bool     last         = taa_route && choices_.UpscalesAtLastPass();
	const bool     exposed      = taa_route && P.taa && (P.taa->IsDraw() || P.taa->numbers.output_scale.Valid() || title_.AppliesExposure());
	const uint32_t game_out_fmt = s.res[kOutput].present ? Gpu::FormatOf(s.res[kOutput].t) : out_p.format;
	const bool     out_fmt_ok   = emulator_.qssr.output_format_ok != nullptr && emulator_.qssr.output_format_ok(game_out_fmt);
	const bool     out_align_ok = (out_p.w & 7u) == 0 && (out_p.h & 7u) == 0;
	const bool     need_stretch = out_p.w != s.n.output.w || out_p.h != s.n.output.h;
	const auto     needs_copy   = [](const Adapters::Resource& b) {
        if (!b.present) return false;
        const auto&    f      = b.t.fields;
        const uint32_t last_m = (f[3] >> 16u) & 0xfu;
        const uint32_t base_s = (f[4] >> 16u) & 0x1fffu;
        const uint32_t depth  = f[4] & 0x1fffu;
        return b.t.BaseLevel() != 0 || last_m != 0 || base_s != 0 || depth != 0;
	};

	Emulator::QssrStart cfg {};
	cfg.max_render_w   = color_p.w;
	cfg.max_render_h   = color_p.h;
	cfg.output_w       = out_p.w;
	cfg.output_h       = out_p.h;
	cfg.color_format   = color_p.format;
	cfg.depth_format   = depth_p.format;
	cfg.motion_format  = motion_p.format;
	cfg.scratch_color  = needs_copy(s.res[kColor]) || last || s.pssr_pack != 0 || (taa_route && P.LastPassHasTable() && choices_.Now().despeckle != 0);
	cfg.scratch_depth  = needs_copy(s.res[kDepth]) || last || (taa_route && P.ViewDepth());
	cfg.scratch_motion = needs_copy(s.res[kMotion]) || last || (taa_route && (P.RebuildsMotion() || P.TaaIsDraw()));
	cfg.scratch_output = needs_copy(s.res[kOutput]) || last || exposed || need_stretch || !out_fmt_ok || !out_align_ok ||
	                     (s.pssr_pack & Adapters::Pssr::kPackTonemap) != 0 || (taa_route && s.raster_history.present);
	cfg.output_format  = cfg.scratch_output ? out_p.format : game_out_fmt;

	auto started = emulator_.qssr.start(cfg);
	if (!started.ok) {
		if (started.no_room) session_.RefuseForMemory();
		LogJson("{\"event\":\"error\",\"what\":\"qssr start\",\"no_room\":%d}", started.no_room ? 1 : 0);
		return false;
	}
	layout_.image = {};
	auto copy_t = [](Gpu::Texture& dst, const std::array<uint32_t, 8>& src) { std::memcpy(dst.fields, src.data(), sizeof(dst.fields)); };
	copy_t(layout_.image[kColor], started.color_t);
	copy_t(layout_.image[kDepth], started.depth_t);
	copy_t(layout_.image[kMotion], started.motion_t);
	copy_t(layout_.image[kOutput], started.output_t);
	inline_output_w_.store(started.ctx_w);
	inline_output_h_.store(started.ctx_h);
	if (!session_.ConnectInline(started.total_bytes, std::move(started.release))) {
		if (started.release) started.release();
		return false;
	}
	BeginHistory();
	return true;
}

// Once there is room: the shared images laid out for this frame's kind, and the server that makes them.
bool Upscaler::SetUp(const CapturedFrame& s) {
	if (!page_.Open()) return false;
	const auto facts  = FactsOf(s);
	const auto fit    = choices_.Upscales() ? fit_.Need() : Upscale::Fit {};
	const auto layout = Upscale::Plan(facts, fit);
	for (unsigned i = 0; i < kResCount; i++) layout_.region[i] = i == kExposure ? Gpu::LinearPlane {} : layout.At(RoleOf(i));
	layout_.output_as_target = layout.output_as_target;
	if (facts.packet) {
		packet_output_w_.store(facts.output.w);
		packet_output_h_.store(facts.output.h);
	}
	LogLayout(facts, fit, layout);
	const auto mode  = choices_.Mode();
	uint64_t   bytes = layout.bytes;
	if (mode == Control::Mode::Off) {
		bytes = 0; // (the choice went back to the title's own upscaler during the start: a stop follows)
	} else if (mode == Control::Mode::Hlx && Upscale::Of(session_.Now().kind).server == Upscale::Server::Inline) {
		if (!SetUpInline(s, facts, layout)) return false;
	} else if (mode == Control::Mode::Hlx) {
		const auto images = bytes == 0 ? std::nullopt
		                               : session_.Connect({.layout       = layout,
		                                                   .create_flags = [this, flags = facts.packet ? s.pssr_flags : 0u] { return CreateFlags(flags); },
		                                                   .pipelining   = !facts.packet,
			                                                   .trial        = TrialOf(s)});
		if (!images) {
			LogJson("{\"event\":\"error\",\"what\":\"hlx server\",\"bytes\":%llu}", static_cast<unsigned long long>(bytes));
			return false;
		}
		for (size_t k = 0; k < std::size(kWireOrder); k++) layout_.image[kWireOrder[k]] = (*images)[k];
		BeginHistory(); // (what the network has now is the trial's)
		if (title_.Switches().diagnostics.dump_count != 0) (void)SetUpStaging(bytes); // (without it the dump says so)
	} else if (!SetUpStaging(bytes)) {
		return false;
	}
	LogJson("{\"event\":\"device\",\"mode\":\"%s\",\"control_va\":\"0x%llx\",\"staging_va\":\"0x%llx\",\"staging_bytes\":%llu}",
	        Control::Name(choices_.Mode()), static_cast<unsigned long long>(page_.Page().Va()), static_cast<unsigned long long>(staging_.Va()),
	        static_cast<unsigned long long>(bytes));
	return true;
}
bool Upscaler::SetUpStaging(uint64_t bytes) { // (a diagnostic mode, or dumps. One that is there is used again: it is never freed, so a restart must not add one)
	if (bytes == 0 || (staging_.Size() < bytes && !staging_.Create(bytes, false))) {
		LogJson("{\"event\":\"error\",\"what\":\"staging buffer\",\"bytes\":%llu}", static_cast<unsigned long long>(bytes));
		return false;
	}
	if (title_.Switches().diagnostics.fill_staging) { // a recognisable pattern: a dump still showing it means no pack dispatch wrote there
		staging_.Sync(true, false);
		std::memset(staging_.Cpu(), 0xAB, bytes);
		staging_.Sync(false, false);
	}
	return true;
}
void Upscaler::ImagesGone() {
	layout_.image            = {};
	layout_.output_as_target = false;
	inline_output_w_         = 0;
	inline_output_h_         = 0;
	made_lines_              = 0;
}

// ---- Memory ----
long Upscaler::NeedMiB(UpscalerKind upscaler, int render_h, int output_h) const {
	return Memory::CountedAgain(Control::UpscalerNeedMiB(upscaler, render_h, output_h, fit_.On()), LastTook(upscaler));
}
void Upscaler::BroughtBack(long mib, bool short_of_memory) {
	const auto took = Memory::Measured(counted_.mib, mib);
	if (took.measured == 0) return;
	auto& last = took_[static_cast<size_t>(counted_.upscaler)];
	if (const auto was = last.load(); short_of_memory && was.counted == took.counted && was.measured > took.measured) return; // (the game has taken the rest)
	last.store(took);
	LogJson("{\"event\":\"upscaler_took\",\"upscaler\":\"%s\",\"counted_mib\":%d,\"mib\":%d}", UpscalerName(counted_.upscaler), took.counted, took.measured);
}
Memory::Room Upscaler::RoomFor(UpscalerKind upscaler, int render_h, int output_h, long given_back) const {
	const auto ms   = Memory::ReadSystemMemory(true);
	const long need = NeedMiB(upscaler, render_h, output_h);
	const auto room = title_.Switches().helper.room_guard ? Memory::Judge(ms, need, given_back) : Memory::Room::Fits;
	LogJson("{\"event\":\"upscaler_room\",\"where\":\"start\",\"upscaler\":\"%s\",\"render_h\":%d,\"output_h\":%d,\"answer\":\"%s\",\"need_mib\":%ld,"
	        "\"given_back_mib\":%ld,\"available_mib\":%ld,\"swappable_mib\":%ld,\"gpu_mib\":%ld,\"gpu_limit_mib\":%ld}",
	        UpscalerName(upscaler), render_h, output_h, Memory::Name(room), need, given_back, ms.available, ms.swappable, ms.gpu, ms.gpu_limit);
	return room;
}
// ---- The watch: a thread of its own, from the first start on ----
// It reads four times a second what memory there is: while the upscaler starts and runs, whether that is too little for it to stay, and while it waits for memory,
// whether there is enough again. The frame worker cannot, which may be waiting for a server that is late for just that reason. At any other time it sleeps.
void Upscaler::WatchFrom(const CapturedFrame& s) { // (a start's own thread)
	std::call_once(watch_started_, [this] { std::thread([this] { Watch(); }).detach(); });
	{
		std::lock_guard lock(watch_mutex_);
		begins_ = s;
	}
	watch_wakes_.notify_one();
}
void Upscaler::Watch() {
	for (bool looks = false;;) {
		if (looks) std::this_thread::sleep_for(std::chrono::milliseconds(250)); // (memory/pressure.h)
		{
			std::unique_lock lock(watch_mutex_);
			if (!looks) watch_wakes_.wait(lock, [this] { return begins_.has_value(); });
			if (begins_) watched_.frame = *std::exchange(begins_, std::nullopt); // (the next start can come between two looks)
		}
		looks = Look();
	}
}
// False: there is nothing to look at before the next start.
bool Upscaler::Look() {
	using Upscale::Phase;
	const auto run = session_.Now();
	if (run.generation != watched_.run) {
		if (run.kind != watched_.kind) watched_.back = Memory::ReturnRule(Memory::ReturnRule::kUpscaler);
		watched_.run      = run.generation;
		watched_.kind     = run.kind;
		watched_.pressure = {};
		watched_.lost     = false;
	}
	const bool guards = title_.Switches().helper.room_guard;
	switch (run.phase) {
		case Phase::Off:
		case Phase::Failed: return false;
		case Phase::Draining:
		case Phase::Stopping: return true;
		case Phase::Waiting: return choices_.Upscales() && LookForItsReturn(run);
		case Phase::Starting:
		case Phase::Running:
		case Phase::Building: break;
	}
	const bool reads_on = tier_.Look(MonoSec()); // which shader set it has taken: that is in a file too
	if (guards) LookAtTheRun(run);
	return guards || reads_on || run.phase == Phase::Starting;
}
// Too little is left for it: it gives its memory back. The game's own upscaler takes over, or plain scaling where that has no memory.
void Upscaler::LookAtTheRun(const Upscale::Machine& run) {
	const auto now = Memory::ReadSystemMemory(true);
	if (Memory::Pressure::BelowMargin(now.available)) session_.NoteShort();
	if (run.phase == Upscale::Phase::Starting) return; // (it is not interrupted)
	if (run.phase == Upscale::Phase::Running) watched_.back.Runs();
	const bool frames = guides_.Stage().Holds();
	if (!watched_.pressure.TooMuch(now, frames) || !session_.GiveWay(run.generation)) return;
	LogJson("{\"event\":\"upscaler_gives_way\",\"available_mib\":%ld,\"swappable_mib\":%ld,\"stall\":%.1f,\"gpu_mib\":%ld,\"framegen_holds\":%d}", now.available,
	        now.swappable, now.stall, now.gpu, frames ? 1 : 0);
}
// It was refused its memory, or has lost it. There is to be room for what it took when it last ran, with what a start gives back; then the next frame starts it,
// and that start looks once more (MakeRoom).
bool Upscaler::LookForItsReturn(const Upscale::Machine& run) {
	constexpr double kToldSec = 60.0;
	constexpr int    kSoon    = 40; // checks: 10 s. What frame generation could take now it would soon have to give back
	using Wait                = Memory::ReturnRule::Wait;
	const auto [render_h, output_h] = LinesFor(watched_.frame); // (by the choices of now: the player may have taken a smaller picture)
	const long need = std::max(0L, NeedMiB(run.kind, render_h, output_h)), back = game_memory_.MiB() + guides_.Stage().HeldMiB();
	if (!std::exchange(watched_.lost, true)) {
		watched_.back.Lost(need);
		watched_.told = 0;
	}
	const auto now  = Memory::ReadSystemMemory(true);
	const auto wait = watched_.back.StillWaits(now, need, back);
	const auto log  = [&](const char* event) {
		LogJson("{\"event\":\"%s\",\"upscaler\":\"%s\",\"why\":\"%s\",\"calm_s\":%.0f,\"need_mib\":%ld,\"given_back_mib\":%ld,\"available_mib\":%ld,"
		        "\"stall\":%.1f,\"gpu_mib\":%ld,\"gpu_limit_mib\":%ld}",
		        event, UpscalerName(run.kind), Memory::Name(wait), watched_.back.CalmSec(), need, back, now.available, now.stall, now.gpu, now.gpu_limit);
	};
	if (wait != Wait::None) {
		soon_.store(wait == Wait::Settling && watched_.back.ChecksLeft() <= kSoon ? run.generation : 0, std::memory_order_release);
		if (watched_.told == 0 || MonoSec() - watched_.told >= kToldSec) {
			watched_.told = MonoSec();
			log("upscaler_waits");
		}
		return true;
	}
	if (session_.RoomAgain(run.generation)) log("upscaler_room_again");
	return false;
}
// After an upscaler has given way in play the game's own does not get back what is lent where that would bring the lack back: plain scaling needs none.
// After a start that was refused, or failed, it does: the game had that memory before, and the system ran with it.
bool Upscaler::GameMemoryFits() const {
	const auto run = session_.Now();
	if (!title_.Switches().helper.room_guard || !run.no_room || run.failed != Upscale::FailedAt::Frame) return true;
	return Memory::Judge(Memory::ReadSystemMemory(true), game_memory_.WholeMiB(), 0) == Memory::Room::Fits;
}
// (An upscaler of Kyty's chosen again meanwhile: the memory would come back beside the helper that starts now. Frames::Decide asks again should that start
// fail.)
void Upscaler::GiveGameMemoryBack() {
	game_memory_.TakeSoon([this] {
		// A helper being stopped goes first (5 s at most): its ~0.5 GB is free before FSR3's memory comes back.
		for (int i = 0; i < 100 && Upscale::StopAhead(session_.Now()); i++) std::this_thread::sleep_for(std::chrono::milliseconds(50));
		if (!Upscale::GameUpscales(session_.Now(), choices_.Upscales())) return Memory::LentMemory::Wish::Unused;
		session_.ForgetServed();
		return GameMemoryFits() ? Memory::LentMemory::Wish::Back : Memory::LentMemory::Wish::NoRoom;
	});
}

void Upscaler::Served(const CapturedFrame& frame, Size picture, float gpu_ms) {
	last_ms_    = gpu_ms;
	made_lines_ = static_cast<int>(picture.h);
	if (session_.ServedInARow() >= 180 && frame.stage != kPssrStage) game_memory_.GiveSoon(); // FSR3's working memory has been idle for ~3 s
}

} // namespace Picture::Run
