// VRR vblank timing (graphics/presentation/vrr.h) and opt-in display vblank lead (displayVblank.h).
#include "graphics/presentation/displayVblank.h"
#include "graphics/presentation/vrr.h"
#include "graphics/presentation/window/frameGenHistory.h"
#include "graphics/native_gpu/upscaler/frameGenGuard.h"
#include "graphics/host_gpu/renderer/cache/presentSource.h"
#include "graphics/host_gpu/renderer/image/imageInfo.h"

#if defined(__linux__)
#include "graphics/native_gpu/upscaler/hlxDescriptors.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

namespace {

namespace Vrr = Libs::VideoOut::Vrr;
using Libs::VideoOut::ParseFlipRateOverride;

constexpr double INF = std::numeric_limits<double>::infinity();

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "VideoOutVrrTests: failed: %s\n", message);
		std::abort();
	}
}

bool Near(double a, double b) {
	return std::fabs(a - b) < 1e-9;
}

void TestFlipDue() {
	Check(ParseFlipRateOverride("0") == 0 && ParseFlipRateOverride("1") == 1 && ParseFlipRateOverride("2") == 2,
	      "explicit flip divider 0, 1, or 2");
	for (const char* value : {static_cast<const char*>(nullptr), "", "auto", "-1", "3", " 1", "1 ", "01"}) {
		Check(ParseFlipRateOverride(value) == -1, "unset or malformed override preserves the guest rate");
	}
	const auto t = Vrr::MakeTiming(60, 0);
	// Rate 0: one period after the last flip; rate 1 (a title capped at 30): two.
	Check(Near(Vrr::FlipDue(1.0, 0, t), 1.0 + 1.0 / 60.0), "rate 0 waits one period");
	Check(Near(Vrr::FlipDue(1.0, 1, t), 1.0 + 2.0 / 60.0), "rate 1 waits two periods");
	Check(Near(Vrr::FlipDue(1.0, 2, t), 1.0 + 3.0 / 60.0), "rate 2 waits three periods");
	// The display's highest refresh bounds it too: a 120 Hz output on a 60 Hz display flips at 60.
	const auto fast = Vrr::MakeTiming(120, 60);
	Check(Near(Vrr::FlipDue(0.0, 0, fast), 1.0 / 60.0), "display refresh bounds the flip");
	Check(Near(Vrr::FlipDue(0.0, 1, fast), 2.0 / 120.0), "flip rate on a faster output");
}

void TestNextVblank() {
	const auto t = Vrr::MakeTiming(60, 60);
	Check(!Vrr::SpareRealSlot(true, false, 0.020, t), "leave retries to the guest");
	Check(!Vrr::SpareRealSlot(false, true, 0.020, t), "no second present at a busy tick");
	Check(!Vrr::SpareRealSlot(false, false, 0.010, Vrr::MakeTiming(120, 60)), "respect display period");
	Check(Vrr::SpareRealSlot(false, false, Vrr::NextVblank(0, INF, false, t), t), "idle tick can show the pending real");
	Check(Vrr::SpareRealSlot(false, false, Vrr::NextVblank(0, INF, true, t), t), "use a pending flip's idle timeout");
	// Nothing to show: one period, as at a fixed rate; a pending flip holds it to the lowest refresh.
	Check(Near(Vrr::NextVblank(0.0, INF, false, t), 1.0 / 60.0), "idle vblank after one period");
	Check(Near(Vrr::NextVblank(0.0, INF, true, t), 1.0 / Vrr::MIN_REFRESH_HZ), "pending flip holds to 48 Hz");
	// A ready flip due 12 ms after the last vblank comes then, not at 16.7 ms.
	Check(Near(Vrr::NextVblank(0.0, 0.012, true, t), 0.012), "flip shown when due");
	// Never two vblanks closer than the minimum gap.
	Check(Near(Vrr::NextVblank(0.0, 0.0, true, t), Vrr::MIN_VBLANK_GAP), "minimum gap between vblanks");
	// A flip due later than the idle vblank waits for the vblank after.
	Check(Near(Vrr::NextVblank(0.0, 0.030, false, t), 1.0 / 60.0), "late due flip after an idle vblank");
}

// Model fixed 2x on a 60 Hz VRR output with a queued guest flip, zero present
// cost and no overlays. Only the time of draining the previous real may move.
void TestEarlyReal() {
	const auto t = Vrr::MakeTiming(60, 60);
	for (const double ready: {1.0 / 60, 1.0 / 30, 0.036}) {
		const double due = std::max(ready, Vrr::FlipDue(0, ready > t.period ? 1 : 0, t));
		const double tick = Vrr::NextVblank(0, due, true, t);
		const bool early = Vrr::SpareRealSlot(tick >= due, false, tick, t);
		const double real = early ? tick : due;
		const double guest = early ? Vrr::NextVblank(tick, due, true, t) : tick;
		Check(Near(guest, due), "spare real leaves the guest flip on schedule in the model");
		Check(Near(real, std::min(due, t.max_hold)), "real drains on idle timeout or next flip");
		Check(early == (ready > t.period), "no spare slot at full cadence");
	}
}

// A title that flips every `frame` seconds (its frame is done `frame` after the previous one was shown,
// or after it was done when that is later), at flip rate `rate`. Returns the times its flips are shown.
std::vector<double> Simulate(double frame, int rate, const Vrr::Timing& t, double seconds, size_t* vblanks) {
	std::vector<double> shown;
	double              last_vblank = 0;
	double              last_flip   = -1.0;
	double              done        = frame;
	*vblanks                        = 0;
	while (last_vblank < seconds) {
		const double due  = std::max(done, Vrr::FlipDue(last_flip, rate, t));
		const double next = Vrr::NextVblank(last_vblank, due, true, t);
		last_vblank       = next;
		(*vblanks)++;
		if (next + 1e-12 >= due) {
			shown.push_back(next);
			last_flip = next;
			done      = std::max(done, next) + frame;
		}
	}
	return shown;
}

// KYTY_VRR_ANCHOR (Vrr::AnchorVblank, Vrr::FlipShownAt). A deterministic wake-up lateness in [0, max_us) per vblank.
struct Lateness {
	uint32_t state;
	double   max_us;
	double   Next() {
		state = state * 1664525u + 1013904223u;
		return static_cast<double>(state >> 8u) / static_cast<double>(1u << 24u) * max_us * 1e-6;
	}
};

// A title at flip rate `rate` whose frame takes `frame` seconds, on a VRR output whose vblank thread wakes `late`
// after each vblank is due; its frames finish `frame` apart unless a flip holds them (extra: one wake-up `stall` seconds late at vblank `stall_at`; rate_after: the flip rate
// from `switch_at` seconds on). Mirrors PresentThread: the vblank counts from AnchorVblank, the due check uses the
// real time, the flip records FlipShownAt. Returns the real show times; `recorded` gets the recorded flip times,
// `woke` every vblank's real time.
struct AnchorRun {
	std::vector<double> shown, recorded, woke;
};
AnchorRun SimulateAnchor(double frame, int rate, bool anchor, Lateness late, double seconds, double stall = 0,
                         size_t stall_at = 0, int rate_after = -1, double switch_at = 1e9) {
	const auto t = Vrr::MakeTiming(60, 60);
	AnchorRun  run;
	double     last_vblank = 0, last_flip = -1.0, done = frame;
	while (last_vblank < seconds) {
		const int    r    = last_vblank >= switch_at && rate_after >= 0 ? rate_after : rate;
		const double due  = std::max(done, Vrr::FlipDue(last_flip, r, t));
		const double next = Vrr::NextVblank(last_vblank, due, true, t);
		double       now  = next + late.Next();
		if (stall != 0 && run.woke.size() == stall_at) {
			now += stall;
		}
		run.woke.push_back(now);
		const double at = Vrr::AnchorVblank(next, now, anchor);
		last_vblank     = at;
		if (now + 1e-4 >= due) { // IsFlipDueLocked with the real time, its 0.1 ms slack
			run.shown.push_back(now);
			last_flip = Vrr::FlipShownAt(at, now, Vrr::FlipDue(last_flip, r, t));
			run.recorded.push_back(last_flip);
			// The title's own work: a frame every `frame` seconds, held back only by the flip it waits on.
			done = std::max(done + frame, now);
		}
	}
	return run;
}

double MeanInterval(const std::vector<double>& v, size_t from = 1) {
	return (v.back() - v[from - 1]) / static_cast<double>(v.size() - from);
}

void TestVrrAnchor() {
	Check(Vrr::ParseVrrAnchor("1") == 1 && Vrr::ParseVrrAnchor("0") == 0, "KYTY_VRR_ANCHOR 0 or 1");
	for (const char* value: {static_cast<const char*>(nullptr), "", "2", "on", "true", "10", " 1", "1 "}) {
		Check(Vrr::ParseVrrAnchor(value) == -1, "unset or malformed KYTY_VRR_ANCHOR keeps the old timing");
	}
	// Anchoring: only a wake-up less than 0.5 ms after the due time; off, never.
	Check(Vrr::AnchorVblank(1.0, 1.0 + 53e-6, true) == 1.0, "a 53 us late wake-up counts from its due time");
	Check(Vrr::AnchorVblank(1.0, 1.0 + 0.0006, true) == 1.0006, "a 0.6 ms late wake-up counts from when it came");
	Check(Vrr::AnchorVblank(1.0, 0.9999, true) == 0.9999, "an early return (stop) counts from now");
	Check(Vrr::AnchorVblank(1.0, 1.0 + 53e-6, false) == 1.0 + 53e-6, "unset: from the wake-up, as before");
	// FlipShownAt: unanchored it is the wake-up; anchored, never before the flip was due, never after now.
	Check(Vrr::FlipShownAt(2.0, 2.0, 1.5) == 2.0 && Vrr::FlipShownAt(2.0, 2.0, 2.00005) == 2.0, "unanchored: now");
	Check(Vrr::FlipShownAt(1.9999, 2.0, 1.5) == 1.9999, "anchored: the vblank's due time");
	Check(Vrr::FlipShownAt(1.9997, 2.0, 1.9998) == 1.9998, "anchored: not before the flip was due");

	const double p60 = 1.0 / 60.0, p30 = 2.0 / 60.0;
	// Idle 60 Hz vblanks (no flip pending) with timer slack: 59.8 Hz unanchored, 60 Hz anchored.
	for (const bool anchor: {false, true}) {
		const auto   t    = Vrr::MakeTiming(60, 60);
		Lateness     late {12345u, 90.0};
		double       last = 0, prev_now = 0, sum = 0, mean_late = 0;
		const size_t n    = 36000; // ten minutes
		for (size_t i = 0; i < n; i++) {
			const double next = Vrr::NextVblank(last, INF, false, t);
			const double l    = late.Next();
			const double now  = next + l;
			mean_late += l / n;
			if (i != 0) {
				sum += now - prev_now;
				// Early real (KYTY_FG_VRR_EARLY_REAL) still sees an idle tick as a spare slot.
				Check(Vrr::SpareRealSlot(false, false, now - last, t), "an idle anchored tick is still a spare slot");
			}
			prev_now = now;
			last     = Vrr::AnchorVblank(next, now, anchor);
		}
		const double mean = sum / static_cast<double>(n - 1);
		Check(anchor ? std::fabs(mean - p60) < 1e-8 : std::fabs(mean - (p60 + mean_late)) < 2e-7,
		      anchor ? "anchored idle vblanks at exactly 60 Hz" : "unanchored idle vblanks drift by the mean lateness");
	}
	// A 30 fps title (flip rate 1, frame done early): 29.9 fps unanchored, 30.000 anchored, and no recorded flip
	// interval shorter than two periods.
	const auto off = SimulateAnchor(0.010, 1, false, Lateness {7u, 90.0}, 120.0);
	const auto on  = SimulateAnchor(0.010, 1, true, Lateness {7u, 90.0}, 120.0);
	Check(MeanInterval(off.shown) > p30 + 20e-6, "unanchored 30 fps runs long (~33.38 ms)");
	Check(std::fabs(MeanInterval(on.shown) - p30) < 1e-7, "anchored 30 fps averages 33.333 ms");
	for (size_t i = 1; i < on.recorded.size(); i++) {
		Check(on.recorded[i] - on.recorded[i - 1] >= p30 - 1e-12, "anchoring never shortens a flip interval");
		Check(on.shown[i] - on.recorded[i] >= 0 && on.shown[i] - on.recorded[i] < Vrr::VRR_ANCHOR_MAX_LATE,
		      "recorded flip time within 0.5 ms before it was shown");
	}
	// Late frames (36 ms at flip rate 1): shown when done, 36 ms apart either way.
	const auto late36 = SimulateAnchor(0.036, 1, true, Lateness {99u, 90.0}, 60.0);
	Check(std::fabs(MeanInterval(late36.shown) - 0.036) < 1e-6, "late 36 ms frames stay 36 ms apart anchored");
	// A 5 ms stall is not anchored and not caught up: no two wake-ups closer than the minimum gap less the anchor bound,
	// and no more vblanks than without the stall.
	const auto stalled = SimulateAnchor(0.010, 1, true, Lateness {5u, 90.0}, 20.0, 0.005, 300);
	const auto smooth  = SimulateAnchor(0.010, 1, true, Lateness {5u, 90.0}, 20.0);
	for (size_t i = 1; i < stalled.woke.size(); i++) {
		Check(stalled.woke[i] - stalled.woke[i - 1] >= Vrr::MIN_VBLANK_GAP - Vrr::VRR_ANCHOR_MAX_LATE, "no catch-up burst");
	}
	Check(stalled.woke.size() <= smooth.woke.size(), "a stall adds no vblanks");
	Check(stalled.shown[stalled.shown.size() / 2 + 1] - stalled.shown[stalled.shown.size() / 2] >= p30 - Vrr::VRR_ANCHOR_MAX_LATE,
	      "after a stall the cadence resumes at 30");
	// A title that changes its flip rate at run time (30 -> 60 at 10 s): every interval keeps the rate it was due at.
	const auto change = SimulateAnchor(0.005, 1, true, Lateness {3u, 90.0}, 20.0, 0, 0, 0, 10.0);
	size_t     first60 = 0;
	for (size_t i = 1; i < change.recorded.size(); i++) {
		const double gap = change.recorded[i] - change.recorded[i - 1];
		Check(gap >= p60 - 1e-12, "no interval below the current flip rate's");
		if (first60 == 0 && change.recorded[i - 1] >= 10.0 + p30) {
			first60 = i;
		}
	}
	Check(first60 != 0 && std::fabs(MeanInterval(change.shown, first60 + 1) - p60) < 1e-7, "60 fps after the change");
	// The report window.
	Vrr::AnchorStats stats;
	for (uint32_t i = 0; i + 1 < Vrr::AnchorStats::kWindow; i++) {
		Check(!stats.Note(i % 2 == 0 ? 50e-6 : 0.0007, i % 2 == 0), "report every 600 vblanks");
	}
	Check(stats.Note(50e-6, true) && stats.over == 299 && stats.anchored == 301 && Near(stats.late_max, 0.0007),
	      "lateness counts");
	stats.Reset();
	Check(stats.n == 0 && stats.late_sum == 0, "reset");
}

#if defined(__linux__)
void TestHelixDescriptors() {
	// Send real SCM_RIGHTS replies. A malformed layout can still transfer
	// kernel references to the receiver, including during truncation.
	int sockets[2];
	Check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) == 0, "Helix socket pair");
	for (int expected: {6, 7}) for (int count: {6, 3, 7, 8}) {
		int sent[8];
		std::fill_n(sent, count, sockets[0]);
		alignas(cmsghdr) char control[CMSG_SPACE(sizeof(sent))] {};
		char byte = 0;
		iovec payload {&byte, 1};
		msghdr message {};
		message.msg_iov = &payload;
		message.msg_iovlen = 1;
		message.msg_control = control;
		message.msg_controllen = CMSG_SPACE(count * sizeof(int));
		auto* c = CMSG_FIRSTHDR(&message);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(count * sizeof(int));
		std::memcpy(CMSG_DATA(c), sent, count * sizeof(int));
		Check(sendmsg(sockets[0], &message, 0) == 1, "send Helix test descriptors");
		int received[7] {-1, -1, -1, -1, -1, -1, -1};
		message.msg_controllen = CMSG_SPACE(sizeof(received));
		Check(recvmsg(sockets[1], &message, MSG_CMSG_CLOEXEC) == 1, "receive Helix test descriptors");
		Check(NativeUpscaler::TakeHlxDescriptors(message, received, expected) == (count == expected), "exact negotiated Helix image count");
		int closed = 0;
		for (int fd: received) {
			if (fd < 0) continue;
			Check(close(fd) == 0, "received handle owned even for invalid layout");
			++closed;
		}
		Check(closed == std::min(count, 7), "all received handles accounted for");
	}
	close(sockets[0]);
	close(sockets[1]);
}
#endif

void TestTemporalHistory() {
	namespace Guard = NativeUpscaler::FrameGenGuard;
	for (auto [h, packed]: {std::pair{720u, 720u}, {1080u, 1080u}, {1296u, 648u}, {1440u, 720u}}) {
		const auto factor = Guard::GuideFactor(h, 1080);
		Check(Guard::PackedExtent(h, factor) == packed && Guard::PackedExtent(h * 16 / 9, factor) == packed * 16 / 9,
		      "live guide capacity matches the packed preset");
	}
	Check(Guard::CanShareGuides(1, false, 1920,1080, 1920,1080, 1920,1080,22, 1920,1080,29), "1:1 HLX and FG guides");
	Check(Guard::CanShareGuides(1, false, 1280,720, 1280,720, 1920,1080,22, 1920,1080,29), "subrect in larger allocation");
	Check(!Guard::CanShareGuides(2, false, 2560,1440, 2560,1440, 2560,1440,22, 2560,1440,29), "reduced guides need nearest depth");
	Check(!Guard::CanShareGuides(1, true, 1920,1080, 1920,1080, 1920,1080,22, 1920,1080,29), "linear depth requires conversion");
	Check(!Guard::CanShareGuides(1, false, 1280,720, 1920,1080, 1920,1080,22, 1920,1080,29), "partial input cannot cover HLX");
	Check(!Guard::CanShareGuides(1, false, 1920,1080, 1920,1080, 1920,1080,22, 1280,720,29), "motion capacity too small");
	Check(!Guard::CanShareGuides(1, false, 1920,1080, 1920,1080, 1920,1080,22, 1920,1080,71), "unsupported motion output");
	namespace H = Libs::Graphics::FrameGen::History;
	NativeUpscaler::FgFrame a {}, b {};
	a.seq=5; a.frame_ms=33.3f; a.fov_y=0.8f;
	a.buffer_generation=1;
	a.depth.width=960; a.depth.height=540;
	a.render_w=1920; a.render_h=1080; a.output_w=3840; a.output_h=2160;
	a.hudless_ok=true; b=a; b.seq++;
	Check(H::Continuous(a,b), "consecutive valid guides");
	b.reset=true; Check(!H::Continuous(a,b), "scene reset breaks history");
	b=a; b.seq+=2; Check(!H::Continuous(a,b), "missed boundary breaks history");
	b=a; b.seq++; b.buffer_generation++; Check(!H::Continuous(a,b), "replacement guide allocation breaks history");
	b=a; b.seq++; b.render_w=1664; Check(!H::Continuous(a,b), "render size change breaks history");
	b=a; b.seq++; b.hudless_ok=false; Check(!H::Continuous(a,b), "HUD source change breaks history");
	b=a; b.seq++; b.frame_ms=std::numeric_limits<float>::quiet_NaN();
	Check(!H::Valid(b) && !H::Continuous(a,b), "nonfinite timing rejected");
	b=a; b.seq++; b.mv_scale[0]=std::numeric_limits<float>::infinity();
	Check(!H::Valid(b), "nonfinite motion metadata rejected");
}

void TestNativeVideoOutUpload() {
	using namespace Libs::Graphics;
	using F = vk::Format;
	ImageInfo info {};
	info.data = {0x10000, 0x2000000};
	info.extent = {3840, 2160, 1};
	info.resources = {1, 1};
	info.tile_mode = Prospero::TileMode::kRenderTarget;
	info.guest_format = Prospero::BufferFormat::k8_8_8_8Srgb;
	info.pixel_format = F::eR8G8B8A8Srgb;
	info.bytes_per_block = 4;
	Check(CanUploadNativeVideoOut(info, F::eR8G8B8A8Unorm), "direct snapshot preserves the encoded sRGB bytes");
	Check(!CanUploadNativeVideoOut(info, F::eB8G8R8A8Unorm), "direct snapshot cannot reorder 8-bit channels");
	info.metadata.compression = VideoOutCompression::Dcc256_256_0;
	Check(!CanUploadNativeVideoOut(info, F::eR8G8B8A8Unorm), "direct snapshot requires an uncompressed source");
	info.metadata.compression = VideoOutCompression::Uncompressed;
	info.resources.layers = 2;
	Check(!CanUploadNativeVideoOut(info, F::eR8G8B8A8Unorm), "direct snapshot requires one layer");
	info.resources.layers = 1;
	info.guest_format = Prospero::BufferFormat::k10_10_10_2UNorm;
	info.pixel_format = F::eA2R10G10B10UnormPack32;
	Check(CanUploadNativeVideoOut(info, info.pixel_format), "direct snapshot accepts identical packed formats");
	Check(!CanUploadNativeVideoOut(info, F::eA2B10G10R10UnormPack32), "packed channel conversion still needs a blit");

	// KYTY_PRESENT_DIRECT_DETILE / KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD (PresentSource).
	namespace Ps = Libs::Graphics::PresentSource;
	using P      = Ps::Path;
	Check(Ps::ParseSwitch("1") && !Ps::ParseSwitch("0") && !Ps::ParseSwitch(nullptr) && !Ps::ParseSwitch("") &&
	          !Ps::ParseSwitch("10") && !Ps::ParseSwitch("on"),
	      "direct detile is on only for exactly 1");
	Check(Ps::Choose(false, false, true, false, true, true) == P::TextureCache, "both switches off: unchanged path");
	Check(Ps::Choose(true, false, true, false, true, true) == P::Mirror, "direct frame upload alone: mirror");
	Check(Ps::Choose(false, true, true, false, true, true) == P::InPlace, "direct detile: in place");
	Check(Ps::Choose(true, true, true, false, true, true) == P::InPlace, "direct detile wins over the mirror");
	Check(Ps::Choose(true, true, false, false, true, true) == P::TextureCache, "non-EOP flips keep the texture-cache path");
	Check(Ps::Choose(true, true, true, true, true, true) == P::TextureCache, "the headset keeps the texture-cache path");
	Check(Ps::Choose(true, true, true, false, false, true) == P::TextureCache,
	      "buffers CanUploadNativeVideoOut refuses keep the texture-cache path");
	Check(Ps::Choose(true, true, true, false, true, false) == P::TextureCache,
	      "only into the renderer's current command buffer");
	// Frame generation's A2R10G10B10 -> A2B10G10R10 swap is refused upstream of the choice.
	Check(Ps::Choose(false, true, true, false, CanUploadNativeVideoOut(info, F::eA2B10G10R10UnormPack32), true) ==
	          P::TextureCache,
	      "FG channel swap keeps the blit");
	const uint64_t size = 3840ull * 2160 * 4;
	Check(Ps::InPlace(1, 64ull << 20, 0, size, size), "one piece holding the buffer: in place");
	Check(Ps::InPlace(1, 64ull << 20, (64ull << 20) - size, size, size), "at the end of its buffer");
	Check(!Ps::InPlace(2, 64ull << 20, 0, size, size), "several pieces: mirror");
	Check(!Ps::InPlace(1, 64ull << 20, 0, size - 4096, size), "a piece shorter than the buffer: mirror");
	Check(!Ps::InPlace(1, 64ull << 20, (64ull << 20) - size + 4096, size, size), "past its buffer's end: mirror");
	Check(!Ps::InPlace(1, 16ull << 20, 32ull << 20, size, size), "offset past its buffer: mirror");
	Check(!Ps::InPlace(0, 0, 0, 0, size) && !Ps::InPlace(1, 64ull << 20, 0, 0, 0), "nothing to read: mirror");
}

void TestTitles() {
	const auto t       = Vrr::MakeTiming(60, 60);
	size_t     vblanks = 0;
	// A title that takes 28 ms a frame: every frame 28 ms apart, where a fixed 60 Hz vblank shows
	// them 33.3 ms apart.
	auto shown = Simulate(0.028, 0, t, 10.0, &vblanks);
	for (size_t i = 1; i < shown.size(); i++) {
		Check(Near(shown[i] - shown[i - 1], 0.028), "28 ms frames shown 28 ms apart");
	}
	// Capped at 30 by its flip rate, a title faster than that still flips at 30.
	shown = Simulate(0.010, 1, t, 10.0, &vblanks);
	for (size_t i = 1; i < shown.size(); i++) {
		Check(Near(shown[i] - shown[i - 1], 2.0 / 60.0), "rate 1 stays at 30 Hz");
	}
	Check(vblanks <= static_cast<size_t>(10.0 * 60.0) + 2, "a 30 Hz title sees at most 60 vblanks a second");
	// At rate 0 a title faster than the output stays at the output's rate.
	shown = Simulate(0.005, 0, t, 10.0, &vblanks);
	for (size_t i = 1; i < shown.size(); i++) {
		Check(Near(shown[i] - shown[i - 1], 1.0 / 60.0), "rate 0 stays at 60 Hz");
	}
	// A late 36 ms frame of a title capped at 30 is shown at 36 ms, not at the 50 ms vblank.
	shown = Simulate(0.036, 1, t, 10.0, &vblanks);
	for (size_t i = 1; i < shown.size(); i++) {
		Check(Near(shown[i] - shown[i - 1], 0.036), "36 ms frames shown 36 ms apart");
	}
}

// The fixed-rate timer's opt-in lead to the display's vblank (graphics/presentation/displayVblank.h).
void TestDisplayVblank() {
	namespace Dv = Libs::VideoOut::DisplayVblank;

	// Opt-in policy: unset, empty, zero, negative, or invalid values stay disabled (0.0).
	Check(Dv::ParseLeadMs(nullptr) == 0.0, "unset KYTY_VBLANK_LEAD_MS defaults to disabled (0.0)");
	Check(Dv::ParseLeadMs("") == 0.0, "empty KYTY_VBLANK_LEAD_MS defaults to disabled (0.0)");
	Check(Dv::ParseLeadMs("0") == 0.0, "zero KYTY_VBLANK_LEAD_MS stays disabled");
	Check(Dv::ParseLeadMs("-2.5") == 0.0, "negative KYTY_VBLANK_LEAD_MS clamps to disabled");
	Check(Dv::ParseLeadMs("invalid") == 0.0, "invalid KYTY_VBLANK_LEAD_MS clamps to disabled");
	Check(Near(Dv::ParseLeadMs("6"), 0.006), "explicit positive KYTY_VBLANK_LEAD_MS enables lead in seconds");
	Check(Near(Dv::ParseLeadMs("1.5"), 0.0015), "fractional positive KYTY_VBLANK_LEAD_MS parses cleanly");

	const double p60 = 1.0 / 60.0;
	Check(Near(Dv::Grid(p60, p60), p60), "a 60 Hz output follows a 60 Hz display");
	Check(Near(Dv::Grid(p60, 1.0 / 59.94), 1.0 / 59.94), "and one a little slower");
	Check(Near(Dv::Grid(p60, 1.0 / 120.0), 1.0 / 120.0), "a 60 Hz output on a 120 Hz display ticks at every second vblank");
	Check(Near(Dv::Grid(1.0 / 120.0, p60), p60 / 2.0), "a 120 Hz output on a 60 Hz display ticks twice a refresh");
	Check(Dv::Grid(p60, 1.0 / 50.0) == 0 && Dv::Grid(p60, 1.0 / 144.0) == 0, "an output the display's rate does not divide is left alone");
	Check(Dv::Grid(p60, 0) == 0, "no display period, no grid");

	// A timer with its own phase reaches the lead and stays there, a step of at most half a millisecond at a time.
	const Dv::Reading display {100.0, 1.0 / 59.95};
	const double      lead  = 0.006;
	double            tick  = 100.0 + 0.0129; // 4 ms short of the lead
	double            worst = 0;
	for (int i = 0; i < 120; i++) {
		const double step = Dv::Correction(tick, p60, display, lead, 0.0005);
		worst             = std::max(worst, std::fabs(step));
		tick += p60 + step;
	}
	const double phase = std::remainder(tick - (display.vblank - lead), display.period);
	Check(worst <= 0.0005 + 1e-12, "the vblanks never jump");
	Check(std::fabs(phase) < 50e-6, "the ticks keep the lead, following the display's rate");
	Check(Dv::Correction(tick, p60, Dv::Reading {100.0, 1.0 / 50.0}, lead, 0.0005) == 0, "no correction without a grid");

	// VRR / FrameGen coexistence: dynamic FSR 3 FG pauses VRR pacing so fixed-rate ticks run.
	Check(Vrr::ShouldPaceVrr(true, false, false), "VRR active when enabled, unpegged, and FG inactive");
	Check(!Vrr::ShouldPaceVrr(true, true, false), "VRR paused when title pegs fixed rate");
	Check(!Vrr::ShouldPaceVrr(true, false, true), "VRR paused when dynamic FSR 3 FG is active");
	Check(!Vrr::ShouldPaceVrr(false, false, false), "VRR stays off when disabled");
}

} // namespace

int main() {
	TestFlipDue();
	TestNextVblank();
	TestEarlyReal();
	TestTitles();
	TestVrrAnchor();
#if defined(__linux__)
	TestHelixDescriptors();
#endif
	TestTemporalHistory();
	TestNativeVideoOutUpload();
	TestDisplayVblank();
	std::printf("VideoOutVrrTests: ok\n");
	return 0;
}
