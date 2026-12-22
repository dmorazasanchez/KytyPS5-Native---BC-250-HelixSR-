// Output-relative live FG quality (src/graphics/native_gpu/upscaler/fgQuality.h): the resolution matrix, the exact
// resource sizes each choice allocates, the memory need, and the TAA live route's transactional height switch.
#include "graphics/native_gpu/upscaler/fgQuality.h"
#include "graphics/native_gpu/upscaler/pssrLive.h"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string_view>

using namespace NativeUpscaler;
using namespace NativeUpscaler::FgQuality;
namespace {
int checks = 0;
void Check(bool ok, const char* message) {
	++checks;
	if (!ok) {
		std::fprintf(stderr, "FAILED %s\n", message);
		std::exit(1);
	}
}
constexpr uint32_t kProfileLines = 1440; // PPSA38500-01.002.001-f32c890c6adf guide_lines
} // namespace

// The matrix and the sizes are compile-time properties as well.
static_assert(Allowed(2160).count == 2 && Allowed(2160).lines[0] == 2160 && Allowed(2160).lines[1] == 1440);
static_assert(Allowed(1440).count == 2 && Allowed(1440).lines[0] == 1440 && Allowed(1440).lines[1] == 1080);
static_assert(Allowed(1080).count == 1 && Allowed(1080).lines[0] == 1080);
namespace {
constexpr Params kDefault {};
constexpr Bytes  kFull1080 = Estimate(MakePlan(3840, 2160, 2160, 1920, 1080, kProfileLines), kDefault);
} // namespace
static_assert(kFull1080.native_guides == 99876864 && kFull1080.native_hudless == 199360512);
static_assert(kFull1080.fi_render == 48955392 && kFull1080.fi_shared == 26542080 && kFull1080.fi_display == 32505856);
static_assert(kFull1080.optical_flow == 9699328 && kFull1080.images == 84541440 && kFull1080.generated == 66846720);
static_assert(kFull1080.Total() == 568328192 && NeedMiB(kFull1080) == 798 && NeedMiB(kFull1080, true) == 513);
static_assert(NeedMiB(Estimate(MakePlan(3840, 2160, 2160, 2560, 1440, kProfileLines), kDefault)) == 941);
static_assert(NeedMiB(Estimate(MakePlan(3840, 2160, 1440, 1920, 1080, kProfileLines), kDefault)) == 604);
static_assert(NeedMiB(Estimate(MakePlan(3840, 2160, 1440, 2560, 1440, kProfileLines), kDefault)) == 746);
int main() {
	// ---- Resolution matrix ----
	Check(Valid(2160, 2160) && Valid(2160, 1440), "4K output offers 2160 and 1440");
	Check(!Valid(2160, 1080) && !Valid(2160, 720) && !Valid(2160, 1296) && !Valid(2160, 0), "4K output offers nothing else (no 720p)");
	Check(Valid(1440, 1440) && Valid(1440, 1080), "1440p output offers 1440 and 1080");
	Check(!Valid(1440, 2160) && !Valid(1440, 720) && !Valid(1440, 960), "1440p output offers nothing else");
	Check(Valid(1080, 1080) && !Valid(1080, 720) && !Valid(1080, 1440) && !Valid(1080, 540), "1080p output offers only 1080");
	Check(Allowed(1800).count == 0 && !Valid(720, 720) && !Full(720), "unsupported outputs do not offer FG");
	Check(Allowed(0).count == 0 && !Valid(0, 0) && Full(0) == 0, "unknown output offers nothing");
	Check(Full(2160) == 2160 && Full(1440) == 1440 && Full(1080) == 1080, "full output is the output height");
	// Default and stored choices: full output unless an offered height was chosen; never lowered.
	Check(Resolve(2160, 0) == 2160 && Resolve(1440, 0) == 1440 && Resolve(1080, 0) == 1080, "default is full output");
	Check(Resolve(2160, 1440) == 1440 && Resolve(1440, 1080) == 1080, "an offered reduced height is kept");
	Check(!Resolve(2160, 720) && !Resolve(2160, 1080) && !Resolve(1080, 1440) && !Resolve(1440, 720),
	      "unsupported requests are refused without substitution");
	Check(Resolve(0, 1440) == 0, "no output, no height");
	// The PS menu cycle.
	Check(Step(2160, 0, 1) == 2160 && Step(2160, 2160, 1) == 1440 && Step(2160, 1440, 1) == 0, "4K: off -> full -> 1440 -> off");
	Check(Step(2160, 0, -1) == 1440 && Step(2160, 1440, -1) == 2160 && Step(2160, 2160, -1) == 0, "4K: reverse cycle");
	Check(Step(1440, 0, 1) == 1440 && Step(1440, 1440, 1) == 1080 && Step(1440, 1080, 1) == 0, "1440p: off -> full -> 1080 -> off");
	Check(Step(1080, 0, 1) == 1080 && Step(1080, 1080, 1) == 0 && Step(1080, 0, -1) == 1080, "1080p: off <-> 1080 only");
	Check(Step(2160, 720, 1) == 2160, "a stale 720 selection steps to full output");
	// Extents: the same floor as the presenter's working target and fg_hudless.s.
	Check(Width(3840, 2160, 2160) == 3840 && Width(3840, 2160, 1440) == 2560, "4K widths");
	Check(Width(2560, 1440, 1440) == 2560 && Width(2560, 1440, 1080) == 1920, "1440p widths");
	Check(Width(1920, 1080, 1080) == 1920 && Width(3440, 1440, 1080) == 2580, "1080p and ultrawide widths");
	Check(WorkingHeight(2160, 2160) == 0 && WorkingHeight(2160, 1440) == 1440 && WorkingHeight(1080, 1080) == 0,
	      "full output needs no working copy");

	// ---- Plans: FG size independent of render size; render-resolution guides ----
	const Plan full1080 = MakePlan(3840, 2160, 2160, 1920, 1080, kProfileLines);
	const Plan full1296 = MakePlan(3840, 2160, 2160, 2304, 1296, kProfileLines);
	const Plan full1440 = MakePlan(3840, 2160, 2160, 2560, 1440, kProfileLines);
	const Plan q1440_1080 = MakePlan(3840, 2160, 1440, 1920, 1080, kProfileLines);
	const Plan q1440_1440 = MakePlan(3840, 2160, 1440, 2560, 1440, kProfileLines);
	for (const Plan* p: {&full1080, &full1296, &full1440}) {
		Check(p->Ok() && p->fg_w == 3840 && p->fg_h == 2160 && !p->working, "2160 FG is 3840x2160 at every render size");
		Check(p->factor == 1 && p->guide_w == p->render_w && p->guide_h == p->render_h, "render-resolution guides at 2160 FG");
	}
	for (const Plan* p: {&q1440_1080, &q1440_1440}) {
		Check(p->Ok() && p->fg_w == 2560 && p->fg_h == 1440 && p->working, "1440 FG is 2560x1440 at every render size");
		Check(p->factor == 1 && p->guide_w == p->render_w && p->guide_h == p->render_h, "render-resolution guides at 1440 FG");
	}
	// Guides never exceed the interpolated height (FSR: renderSize <= displaySize) nor the profile's capacity.
	const Plan native1440 = MakePlan(2560, 1440, 1080, 2560, 1440, kProfileLines);
	Check(native1440.fg_w == 1920 && native1440.fg_h == 1080 && native1440.factor == 2 && native1440.guide_w == 1280 &&
	          native1440.guide_h == 720, "1080 FG on a native 1440p render packs its guides by 2");
	const Plan out1080 = MakePlan(1920, 1080, 1080, 1280, 720, kProfileLines);
	Check(out1080.fg_w == 1920 && out1080.fg_h == 1080 && !out1080.working && out1080.factor == 1 && out1080.guide_h == 720,
	      "1080p output: full-output FG with 720-line render guides");
	Check(MakePlan(3840, 2160, 2160, 2560, 1440, 1080).factor == 2, "the profile's guide capacity caps the guide lines");
	Check(!MakePlan(3840, 2160, 0, 1920, 1080, kProfileLines).Ok() && !MakePlan(0, 0, 2160, 1920, 1080, kProfileLines).Ok(),
	      "incomplete plans are rejected");

	// ---- Resource sizes ----
	Check(ImageBytes(3840, 2160, 4) == 33423360 && ImageBytes(1920, 1080, 4) == 8847360 && ImageBytes(1, 1, 4) == 0x10000,
	      "64 KiB-block image sizes");
	Check(ImageBytes(1920, 1080, 2) == 4718592 && ImageBytes(3840, 2160, 1) == 8847360, "R8G8 and R8 image sizes");
	Check(FullMips(1920, 1080) == 11 && FullMips(1, 1) == 1 && FullMips(640, 360) == 10, "the SDK's full mip chain");
	const Params k {};
	for (auto out: {2160u, 1440u, 1080u}) {
		for (auto lines: {2160u, 1440u, 1080u, 720u}) {
			const auto p = MakePlan(out * 16 / 9, out, lines, 1280, 720, kProfileLines, 2160);
			Check(p.Ok() == Valid(out, lines), "only the five offered plans can allocate");
			if (!p.Ok()) {
				Check(NeedMiB(Estimate(p)) < 0, "invalid plans fail the memory guard");
				continue;
			}
			Check(p.fg_h == lines && p.fg_w == lines * 16 / 9 && p.working == (lines != 2160), "actual 4K source to selected display");
			Check(MatchesSource(3840, 2160, lines) && MatchesSource(p.fg_w, p.fg_h, lines), "physical and logical input extents");
			Check(Estimate(p).native_hudless == HudlessSlotBytes(p) * k.sets, "one exact HUD-less slot per set");
		}
	}
	Check(!MatchesSource(1920, 1080, 1440) && !MatchesSource(3440, 1440, 1440), "no undersized or wrong-aspect source");
	const auto logical = MakePlan(2560, 1440, 1440, 1280, 720, kProfileLines);
	const auto physical = MakePlan(2560, 1440, 1440, 1280, 720, kProfileLines, 2160);
	Check(Estimate(physical).images == Estimate(logical).images,
	      "strict fixed 2x HUD-less skips working_current even on a 4K composite");
	Params non_ext = k;
	non_ext.external = false;
	Check(Estimate(physical, non_ext).images == Estimate(logical, non_ext).images + ImageBytes(2560, 1440, 4),
	      "non-external working mode still accounts for working_current");
	// Full output, 1080 render: every component, summed by hand from the SDK resource table.
	const Bytes b = Estimate(full1080, k);
	Check(GuidePlaneBytes(full1080) == 8323072 && HudlessSlotBytes(full1080) == 33226752, "4K plane and HUD-less slot");
	Check(b.native_guides == 99876864 && b.native_hudless == 199360512, "4K native guide buffer");
	Check(b.fi_render == 48955392 && b.fi_shared == 26542080 && b.fi_display == 23658496 + 8847360, "FSR 3.1 FI resources");
	Check(b.optical_flow == 9699328, "optical flow resources");
	Check(b.images == 84541440 && b.generated == 66846720, "Kyty images and generated frames");
	Check(b.Total() == 568328192 && NeedMiB(b) == 798 && NeedMiB(b, true) == 513, "full 4K need");
	// SDK history copy instead of the alternating HUD-less images: one display-sized texture each way.
	Params sdk = k;
	sdk.external = false;
	const Bytes c = Estimate(full1080, sdk);
	Check(c.fi_display == b.fi_display + ImageBytes(3840, 2160, 4) && c.images + ImageBytes(3840, 2160, 4) == b.images &&
	          c.Total() == b.Total(), "external history moves memory, does not add any");
	// The other configurations: what the guard will ask for.
	Check(NeedMiB(Estimate(full1440, k)) == 941, "full 4K at 1440 render");
	Check(NeedMiB(Estimate(q1440_1080, k)) == 604, "1440 FG at 1080 render");
	Check(NeedMiB(Estimate(q1440_1440, k)) == 746, "1440 FG at 1440 render");
	Check(Estimate(q1440_1080, k).Total() < b.Total() && Estimate(full1080, k).Total() < Estimate(full1296, k).Total() &&
	          Estimate(full1296, k).Total() < Estimate(full1440, k).Total(), "sizes grow with FG height and render size");
	Params mv = k;
	mv.mv_check = true;
	Check(Estimate(full1080, mv).images == b.images + 2 * ImageBytes(1920, 1080, 4) + ImageBytes(1920, 1080, 1) + ImageBytes(1920, 1080, 4),
	      "motion-vector check images");
	Check(Estimate(Plan {}, k).Total() == 0, "no plan, no bytes");

	// ---- Memory guard with the new need ----
	using PssrLive::FgKeepSafe;
	Check(!FgKeepSafe(-1, 12000, 14336) && !FgKeepSafe(1600, -1, 14336), "missing live telemetry fails closed");
	using PssrLive::FgStartSafe;
	Check(FgStartSafe(1750, 11200, 14336, 0.2, 798), "full 4K fits a typical FG-off BC-250 GTA session");
	Check(!FgStartSafe(1400, 11200, 14336, 0.2, 798), "but not where it would leave less than the pause floor + hysteresis");
	Check(FgStartSafe(1400, 11200, 14336, 0.2, 604), "where 1440 FG still fits");
	Check(!FgStartSafe(1750, 12400, 14336, 0.2, 941), "GTT ceiling refuses full 4K at 1440 render");
	Check(!FgStartSafe(1600, 11400, 14336, 0.2, 961), "start never leaves MemAvailable under 640 MiB");
	Check(FgStartSafe(1600, 11400, 14336, 0.2, 960), "exactly 640 MiB left is accepted");

	Check(!FgStartSafe(2000, 10000, 14336, -1, 200), "missing pressure sample blocks start");
	const auto high = OpticalFlow(3840, 2160, 2), mid = OpticalFlow(2560, 1440, 2), low = OpticalFlow(1920, 1080, 2);
	Check(high.width == 1920 && high.height == 1080 && high.vectors_w == 240 && high.vectors_h == 135, "4K flow grid");
	Check(mid.width == 1280 && mid.height == 720 && mid.vectors_w == 160 && mid.vectors_h == 90, "1440p flow grid");
	Check(low.width == 960 && low.height == 540 && low.vectors_w == 120 && low.vectors_h == 68, "1080p partial edge block");
	PairTracker pairs;
	Check(!pairs.Present(1, false, true) && !pairs.Present(1, true, true) && !pairs.Present(2, false, true), "mismatched parent");
	Check(!pairs.Present(2, true, true) && pairs.Present(2, false, true), "same parent proves one pair");
	Check(!pairs.Present(2, true, true) && !pairs.Present(2, false, true), "repeated presents cannot prove a second pair");
	Check(!pairs.Present(3, true, true) && !pairs.Present(3, false, false) && !pairs.Present(3, false, true), "lost generator clears evidence");
	// ---- TAA live route transaction ----
	for (auto output: {2160u, 1440u, 1080u}) {
		Switch live;
		SwitchInput tick;
		for (auto lines: {output, Step(output, output, 1), output}) {
			if (!lines || lines == live.committed) continue;
			Check(live.Request(output, lines), "accept offered quality");
			if (tick.fg_on) Check(live.Step(tick) == SwitchAction::StopFg, "drain previous quality");
			tick.fg_on = false;
			tick.fg_idle = true;
			Check(live.Step(tick) == SwitchAction::StartFg, "start offered quality");
			tick.fg_on = true;
			tick.fg_idle = false;
			tick.live_lines = lines;
			tick.pairs += 3;
			Check(live.Step(tick) == SwitchAction::Commit && live.committed == lines, "commit only requested quality");
		}
	}
	Switch s;
	SwitchInput in;
	in.now = 1;
	Check(s.Request(1440, 1080), "enable reduced quality from Off");
	in.fg_idle = true;
	Check(s.Step(in) == SwitchAction::StartFg && !s.committed, "enable waits for pairs");
	in.fg_failed = true;
	Check(s.Step(in) == SwitchAction::Rollback && s.target == 0, "failed initial start restores Off");
	in.fg_failed = false;
	Check(s.Step(in) == SwitchAction::Commit && !s.committed && !s.Pending(), "initial failure drains before retry");
	in.fg_idle = false;
	s.committed = 2160;
	Check(!s.Request(2160, 720) && !s.Request(2160, 1080) && !s.Request(2160, 2160), "only another offered height");
	{ // another FG backend at the same height: the running one drains, then the new one starts
		Switch b = s;
		Check(!b.Request(2160, 720, true) && b.Request(2160, 2160, true) && b.Pending(), "a backend change keeps the height");
		Check(!b.Request(2160, 2160, true), "forced, still one switch at a time");
		SwitchInput bin = in;
		bin.fg_on = true;
		Check(b.Step(bin) == SwitchAction::StopFg, "a backend change drains the running FG first");
	}
	Check(s.Request(2160, 1440) && s.Pending() && !s.Request(2160, 2160), "one switch at a time");
	in.fg_on = true;
	Check(s.Step(in) == SwitchAction::StopFg, "drain the running FG first");
	in.fg_on = false;
	Check(s.Step(in) == SwitchAction::None, "wait for the release");
	in.fg_idle = true;
	in.pairs = 100;
	Check(s.Step(in) == SwitchAction::StartFg && s.phase == Switch::Phase::Verify, "start at the new height once idle");
	in.fg_on = true;
	in.fg_idle = false;
	in.live_lines = 2160; // a stale interpolator must never prove the new height
	in.pairs = 110;
	Check(s.Step(in) == SwitchAction::None, "pairs at the old height do not commit");
	in.live_lines = 1440;
	in.pairs = 112;
	Check(s.Step(in) == SwitchAction::None, "fewer than three pairs do not commit");
	in.pairs = 113;
	Check(s.Step(in) == SwitchAction::Commit && s.committed == 1440 && !s.Pending() && !s.rollback, "commit at the proven height");
	// Memory refusal: roll back to the committed height, never to another one.
	Check(s.Request(2160, 2160), "request full output");
	in.now = 20;
	Check(s.Step(in) == SwitchAction::StopFg, "drain 1440");
	in.fg_on = false;
	in.fg_idle = true;
	in.live_lines = 0;
	Check(s.Step(in) == SwitchAction::StartFg, "try full output");
	in.mem_blocked = true;
	Check(s.Step(in) == SwitchAction::Rollback && s.target == 1440 && s.rollback && std::string_view(s.reason).size() > 0,
	      "memory refusal restores 1440");
	in.mem_blocked = false;
	Check(s.Step(in) == SwitchAction::StartFg && s.target == 1440, "restart the committed height");
	in.fg_on = true;
	in.fg_idle = false;
	in.live_lines = 1440;
	in.pairs = 114; // (pairs count from the restart: 113)
	Check(s.Step(in) == SwitchAction::None, "the restored height is proven like any other");
	in.pairs = 116;
	Check(s.Step(in) == SwitchAction::Commit && s.committed == 1440 && s.rollback, "restored and reported");
	// Allocation failure and deadline: rollback, and a failed rollback stops (FG off, the reason kept).
	Check(s.Request(2160, 2160), "request full output again");
	in.now = 40;
	s.Step(in); // StopFg
	in.fg_on = false;
	in.fg_idle = true;
	Check(s.Step(in) == SwitchAction::StartFg, "start 2160");
	in.fg_failed = true;
	Check(s.Step(in) == SwitchAction::Rollback && s.target == 1440, "allocation failure rolls back");
	Check(s.Step(in) == SwitchAction::StartFg, "restart 1440");
	in.now = 60;
	Check(s.Step(in) == SwitchAction::Failed && s.phase == Switch::Phase::Failed, "a failed rollback stops for good");
	Check(s.Step(in) == SwitchAction::None && !s.Request(2160, 1440), "a failed switch does nothing more");
	// Drain timeout: never reuse or free buffers the GPU may still use.
	Switch d;
	d.committed = 1440;
	SwitchInput din;
	din.now = 1;
	din.fg_on = false;
	din.fg_idle = false;
	Check(d.Request(2160, 2160) && d.Step(din) == SwitchAction::None, "draining");
	din.now = 12;
	Check(d.Step(din) == SwitchAction::Failed && d.phase == Switch::Phase::Failed, "drain timeout is final");
	// Deadline without pairs.
	Switch t;
	t.committed = 2160;
	SwitchInput tin;
	tin.now = 1;
	tin.fg_idle = true;
	Check(t.Request(2160, 1440) && t.Step(tin) == SwitchAction::StartFg, "start 1440");
	tin.now = 14;
	tin.live_lines = 1440;
	Check(t.Step(tin) == SwitchAction::Rollback && t.target == 2160, "no pairs within 12 s rolls back");

	std::printf("native_fg_quality_tests: %d checks passed\n", checks);
	return 0;
}
