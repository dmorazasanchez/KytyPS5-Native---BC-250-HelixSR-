// PSSR packets on the BC-250 native path (upscaler/pssrBridge.h): which packets the GPU-side spatial upscale may take
// (KYTY_NATIVE_PSSR=linear), the opt-in HLX HDR contract, and the probe's bounded
// log policy. The generic fixture exercises the legacy output restriction.
// TestCapturedViews covers the observed GTA mfsr2 shapes independently.
#include "loader/gtaPssr.h"
#include "graphics/native_gpu/upscaler/frameGenGuard.h"
#include "graphics/native_gpu/upscaler/hlxLayout.h"
#include "graphics/native_gpu/upscaler/baseLive.h"
#include "graphics/native_gpu/upscaler/pssrBridge.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

using namespace NativeUpscaler::PssrBridge;

namespace {

int g_checks = 0;
void Check(bool value, const char* message) {
	++g_checks;
	if (!value) {
		std::fprintf(stderr, "NativeGpuPssrBridgeTests: failed: %s\n", message);
		std::abort();
	}
}

constexpr uint32_t kRgba16f = 71, kR11g11b10f = 36, kR32f = 22, kRg16f = 29, kRgba8 = 10, kR8 = 1;

void SetTexture(uint32_t (&t)[8], uint32_t w, uint32_t h, uint32_t format, uint64_t address, uint32_t tile = 1) {
	std::memset(t, 0, sizeof(t));
	t[0] = static_cast<uint32_t>(address >> 8u);
	t[1] = static_cast<uint32_t>(address >> 40u) | (((w - 1u) & 3u) << 30u) | (format << 20u);
	t[2] = ((w - 1u) >> 2u) | ((h - 1u) << 14u);
	t[3] = (9u << 28u) | (tile << 20u) | 0xfacu; // 2D, X Y Z W in order
}

struct Packet {
	Pssr::Request   r {};
	Pssr::Extension e {};
};
Packet Gta1080() {
	Packet p;
	SetTexture(p.r.output, 3840, 2160, kR11g11b10f, 0x100000000ull);
	SetTexture(p.r.input, 2560, 1440, kRgba16f, 0x200000000ull, 27);
	SetTexture(p.r.depth, 2560, 1440, kR32f, 0x300000000ull, 27);
	SetTexture(p.r.motion, 2560, 1440, kRg16f, 0x400000000ull, 27);
	p.r.width        = 1920;
	p.r.height       = 1080;
	p.r.flags        = Pssr::kReverseDepth;
	p.r.pre_exposure = 1.0f;
	p.r.motion_scale[0] = p.r.motion_scale[1] = 1;
	p.r.context = 42;
	p.e.context_width = 3840;
	p.e.context_height = 2160;
	p.e.title_flags = p.r.flags;
	p.e.magic        = Pssr::ExtensionMagic;
	p.e.dwords       = Pssr::ExtensionDwords;
	p.e.source       = static_cast<uint32_t>(Pssr::Source::Mfsr2);
	p.e.present      = Pssr::kHasColorSpace;
	return p;
}
Verdict AssessGpu(const Packet& p, bool ext = true) { return Assess(true, p.r, ext ? &p.e : nullptr, false, false, true); }

void TestExposureLayout() {
	HlxWire::Layout l {};
	l.magic = HlxWire::kSix;
	l.count = 6;
	Check(l.Bytes() == 216 && l.ReplyBytes() == 56 && l.Valid(216), "KHL1 sizes");
	Check(!l.Valid(248), "KHL1 with trailing region");
	l.magic = HlxWire::kSeven;
	l.count = 7;
	l.flags = 0x49;
	l.r[0] = {0, 1920, 1080, 1920, 71, 8, 0};
	l.r[1] = {16646144, 1920, 1080, 1920, 22, 4, 0};
	l.r[2] = {24969216, 1920, 1080, 1920, 29, 4, 0};
	l.r[3] = {33292288, 1, 1, 256, 1, 1, 0};
	l.r[4] = {33357824, 1, 1, 256, 1, 1, 0};
	l.r[5] = {33423360, 3840, 2160, 3840, 71, 8, 0};
	l.exposure = {(33423360 + 3840 * 2160 * 8 + 65535) & ~65535, 1, 1, 64, 22, 4, 0};
	l.total = l.exposure.offset + 65536;
	Check(l.Bytes() == 248 && l.ReplyBytes() == 64 && l.Valid(248), "KHL2 exact");
	Check(!l.Valid(216) && !l.Valid(249), "truncated and oversized");
	auto bad = l;
	bad.count = 6;
	Check(!bad.Valid(248), "missing seventh descriptor");
	bad = l;
	bad.flags |= 32;
	Check(!bad.Valid(248), "no auto exposure with title value");
	bad = l;
	bad.exposure.format = 77;
	Check(!bad.Valid(248), "wire requires R32F");
	bad = l;
	bad.exposure.offset = bad.r[5].offset;
	Check(!bad.Valid(248), "exposure alias");
	// KHL2 live resize sizes: 2304x1296 (Balanced) and 2560x1440 (Quality) -> 3840x2160 + 1x1 R32F exposure.
	const auto make_khl2 = [](uint32_t rw, uint32_t rh) {
		HlxWire::Layout k {};
		k.magic = HlxWire::kSeven;
		k.count = 7;
		k.flags = 0x49;
		auto align64k = [](uint64_t v) { return (v + 65535u) & ~uint64_t{65535u}; };
		uint64_t off = 0;
		auto add = [&](uint32_t w, uint32_t h, uint32_t stride, uint32_t fmt, uint32_t bpp) {
			HlxWire::Region reg {off, w, h, stride, fmt, bpp, 0};
			off = align64k(off + uint64_t(stride) * h * bpp);
			return reg;
		};
		k.r[0] = add(rw, rh, rw, 71, 8);
		k.r[1] = add(rw, rh, rw, 22, 4);
		k.r[2] = add(rw, rh, rw, 29, 4);
		k.r[3] = add(1, 1, 256, 1, 1);
		k.r[4] = add(1, 1, 256, 1, 1);
		k.r[5] = add(3840, 2160, 3840, 71, 8);
		k.exposure = add(1, 1, 64, 22, 4);
		k.total = off;
		return k;
	};
	const auto k1296 = make_khl2(2304, 1296);
	const auto k1440 = make_khl2(2560, 1440);
	Check(k1296.Valid(248), "KHL2 Balanced 2304x1296");
	Check(k1440.Valid(248), "KHL2 Quality 2560x1440");
	auto mismatch = k1296;
	mismatch.r[1].w = 1920;
	mismatch.r[1].h = 1080;
	Check(!mismatch.Valid(248), "KHL2 rejects mismatched depth dimensions");
	const auto k1656 = make_khl2(2944, 1656);
	Check(!k1656.Valid(248), "KHL2 rejects unsupported 1656p render size");
	const auto k720 = make_khl2(1280, 720);
	Check(!k720.Valid(248), "KHL2 rejects unsupported 720p render size");
}

void TestCapturedViews() {
	namespace Base = Loader::GtaPssr;
	Base::Renderer state {0, 0x30, 5, 1920, 1080, 3840, 2160, 3840, 2160, 0x2d80};
	Check(state.Ready(), "base mode 5 sizing and pool");
	state.soc = 1;
	Check(!state.Ready(), "refuse Trinity");
	state.soc = 0;
	state.mode = 6;
	Check(!state.Ready(), "refuse TAA");
	state.mode = 5;
	state.post_w = 1920;
	Check(!state.Ready(), "refuse smaller post chain");
	struct Block { uint64_t offset, size; } blocks[] = {{0, Base::kBlock}, {Base::kBlock, Base::kBlock}};
	Check(Base::Contiguous(blocks, 2, 2), "dmem units");
	blocks[1].offset *= 2;
	Check(!Base::Contiguous(blocks, 2, 2), "hole");
	blocks[0].offset = Base::kBudget - Base::kBlock;
	blocks[1].offset = Base::kBudget;
	Check(!Base::Contiguous(blocks, 2, 2), "outside base budget");
	Packet p = Gta1080();
	p.e.dispatch_id = p.e.context_generation = 1;
	SetTexture(p.r.output, 3840, 2160, kRgba16f, 0x100000000ull, 27);
	SetTexture(p.r.input, 1920, 1080, kRgba16f, 0x200000000ull, 27);
	SetTexture(p.r.depth, 1920, 1080, kR32f, 0x300000000ull, 24);
	SetTexture(p.r.motion, 1920, 1080, kRg16f, 0x400000000ull, 27);
	SetTexture(p.r.exposure, 1, 1, 77, 0x500000000ull);
	p.r.depth[6] = p.r.motion[6] = 1u << 21u;
	p.r.depth[3] = (p.r.depth[3] & ~4095u) | 516;
	p.r.motion[3] = (p.r.motion[3] & ~4095u) | 556;
	p.e.present |= Pssr::kHasDepthRange;
	p.e.depth_range[0] = 0.15f;
	p.e.depth_range[1] = 10000;
	// Captured scene projection independently pins the two planes and
	// pixel jitter. This fixture never enters a guest command buffer.
	float proj[16] {};
	proj[5] = 6.249f;
	proj[0] = proj[5] * 9 / 16;
	proj[8] = 0.09375f / 960;
	proj[9] = -0.0185185671f / 540;
	proj[10] = 0.15f / (10000 - 0.15f);
	proj[11] = -1;
	proj[14] = proj[10] * 10000;
	p.r.jitter[0] = -0.09375f;
	p.r.jitter[1] = -0.0185185671f;
	NativeUpscaler::Temporal::CameraPlanes camera;
	Check(MatchProjection(p.r, p.e, proj, &camera), "same scene camera and jitter");
	proj[8] *= -1;
	Check(!MatchProjection(p.r, p.e, proj, &camera), "jitter sign mismatch");
	proj[8] *= -1;
	proj[10] *= 2;
	Check(!MatchProjection(p.r, p.e, proj, &camera), "reject different range");
	auto base = [&] { return Assess(true, p.r, &p.e, false, false, true, {}, true); };
	Check(!AssessGpu(p).LinearReady(), "new output forbidden without session");
	Check(base().TemporalReady() && HlxContract(p.r, p.e, base()), "title mfsr2 descriptors");
	p.r.output[6] |= 1u << 21u;
	Check(!base().LinearReady(), "compressed output");
	p.r.output[6] = 0;
	p.e.dispatch_id = 0;
	Check(!base().LinearReady(), "no title ID");
	p.e.dispatch_id = 3;
	p.r.exposure[0] = p.r.motion[0];
	Check(!base().LinearReady(), "exposure aliases motion");
}

// The base-mode unlocks' contract (BaseMfsr2: Ghost of Yotei, Marvel's Wolverine), beside GTA VI's exact one.
void TestBaseTitles() {
	Packet p = Gta1080();
	p.e.dispatch_id = 1;
	p.e.context_generation = 1;
	SetTexture(p.r.output, 3840, 2160, kRgba16f, 0x100000000ull, 27);
	auto verdict = [&] { return Assess(true, p.r, &p.e, false, false, true, {}, true, false); };
	auto ready   = [&] { return verdict().TemporalReady() && HlxContract(p.r, p.e, verdict(), false); };
	Check(ready(), "a render rectangle inside larger targets, RGBA16F output");
	SetTexture(p.r.input, 3840, 2160, kR11g11b10f, 0x200000000ull, 27);
	SetTexture(p.r.depth, 3840, 2160, kR32f, 0x300000000ull, 24);
	SetTexture(p.r.motion, 3840, 2160, kRg16f, 0x400000000ull, 27);
	p.r.width = 3840, p.r.height = 2160;
	Check(ready(), "native 4K render, no upscaling (Marvel's Wolverine Fidelity)");
	const Packet good = p;
	p.r.width = 3848;
	Check(!ready(), "render larger than the context");
	p = good, p.e.context_width = 1920, p.e.context_height = 1080;
	Check(!ready(), "context smaller than the render");
	p = good, p.r.output[0] = p.r.input[0], p.r.output[1] = (p.r.output[1] & ~0xffu) | (p.r.input[1] & 0xffu);
	Check(!ready(), "output aliases the colour input");
	p = good, p.r.output[6] |= 1u << 21u;
	Check(!ready(), "a DCC output an image store would not keep coherent");
	p = good, p.e.dispatch_id = 0;
	Check(!ready(), "not one of the HLE's dispatches");
	p = good;
	Check(!Assess(true, p.r, &p.e, false, false, true, {}, true, true).LinearReady(), "GTA VI's contract stays exact");
	p = good, p.r.width = 2560, p.r.height = 1440, p.e.context_width = 2560, p.e.context_height = 1440;
	SetTexture(p.r.output, 2560, 1440, kRgba16f, 0x100000000ull, 27);
	Check(ready(), "a 1440p output at a 1440p render (Marvel's Wolverine loading)");
	Check(Libs::Graphics::Pssr::OutputSize(3840, 2160, 2560, 1440) == std::pair(2560u, 1440u), "an output below the context gives the size");
	Check(Libs::Graphics::Pssr::OutputSize(3840, 2160, 3840, 2176) == std::pair(3840u, 2160u), "padding past the context does not");
	Check(Libs::Graphics::Pssr::OutputSize(3840, 2160, 2560, 2160) == std::pair(3840u, 2160u), "another shape is no output size");
	Check(Libs::Graphics::Pssr::OutputSize(3840, 2160, 640, 360) == std::pair(3840u, 2160u), "nor is one below the smallest context");
	OutputSettle s;
	Check(s.Settled(3840, 2160, 3840, 2160), "the helper's own size");
	for (uint32_t i = 1; i < OutputSettle::kFrames; ++i) Check(!s.Settled(2560, 1440, 3840, 2160), "a passing size keeps the helper");
	Check(s.Settled(3840, 2160, 3840, 2160), "back to the helper's size");
	for (uint32_t i = 1; i < OutputSettle::kFrames; ++i) Check(!s.Settled(2560, 1440, 3840, 2160), "counted from the start again");
	Check(s.Settled(2560, 1440, 3840, 2160), "a size that lasts is followed");
	Check(s.Settled(3840, 2160, 2560, 1440), "a larger size is followed at once");
}

void TestBaseLive() {
	using namespace NativeUpscaler::BaseLive;
	Check(LevelOf(1440) == 10 && LevelOf(1296) == 12 && LevelOf(1080) == 15 && LevelOf(1000) == -1, "heights as levels");
	Check(Next(1440, 1440, 1) == 1080 && Next(1080, 1440, -1) == 1440 && Next(1296, 1440, 1) == 1440, "three sizes in a ring");
	Check(Next(1440, 1656, 1) == 1656 && Next(1656, 1656, 1) == 1080, "a larger launch size stays a choice");
	Check(Next(1296, 1440, -1, kWolverineLowest) == 1152 && Next(1440, 1440, 1, kWolverineLowest) == 1152, "Wolverine's lowest step");
	Check(Performance(1440) == 960 && Performance(1080) == 720, "Performance keeps the ratio");
}

void TestReference() {
	const Packet p = Gta1080();
	const Verdict v = AssessGpu(p);
	Check(v.linear == 0, "the GTA VI reference packet passes the linear checks");
	Check(v.temporal == 0, "and has every input a temporal bridge needs");
	Check(v.LinearReady() && v.TemporalReady(), "ready either way");
	Check(AssessGpu(p, false).temporal == kNoExtension, "a version 1 packet: only the extension is unknown");
	Check(AssessGpu(p, false).LinearReady(), "a version 1 packet still takes the linear path");
	Packet q = p;
	q.r.width  = 2560;
	q.r.height = 1440;
	Check(AssessGpu(q).LinearReady(), "1440p render (the cap) is in scope");
}

void TestLinearRefusals() {
	const auto refused = [](const Packet& p, uint32_t bit, const char* what, bool compute = false, bool cond = false, bool barrier = true) {
		const Verdict v = Assess(true, p.r, &p.e, compute, cond, barrier);
		Check((v.linear & bit) != 0, what);
		Check(!v.LinearReady() && !v.TemporalReady(), what);
	};
	const Packet base = Gta1080();
	refused(base, kComputeRing, "compute ring", true);
	refused(base, kInCondExec, "inside COND_EXEC", false, true);
	refused(base, kNoBarrier, "no fence for the barrier", false, false, false);
	Packet p = base;
	SetTexture(p.r.output, 3840, 2160, kRgba16f, 0x100000000ull);
	refused(p, kOutputFormat, "output not 11_11_10 float");
	p = base;
	SetTexture(p.r.output, 3840, 2160, kR11g11b10f, 0x100000000ull, 27);
	refused(p, kOutputTiling, "output not standard 256B");
	p = base;
	p.r.output[6] |= 1u << 21u;
	refused(p, kOutputCompressed, "DCC on the output");
	p = base;
	p.r.output[3] = (p.r.output[3] & ~0xfffu) | 0xc6eu; // Z Y X W: BGR order
	refused(p, kOutputSwizzle, "output channels not in order");
	p = base;
	p.r.output[3] |= 1u << 16u; // last level 1
	refused(p, kOutputNot2D, "output with two levels");
	p = base;
	std::memset(p.r.output, 0, sizeof(p.r.output));
	refused(p, kOutputNot2D, "null output");
	p = base;
	SetTexture(p.r.input, 2560, 1440, kRgba8, 0x200000000ull, 27);
	refused(p, kColorFormat, "colour not a PSSR colour format");
	p = base;
	p.r.input[3] = (p.r.input[3] & ~(0xfu << 28u)) | (10u << 28u); // 3D
	refused(p, kColorNot2D, "3D colour");
	p = base;
	p.r.input[3] |= (1u << 12u) | (1u << 16u); // base level 1 of two
	refused(p, kColorNot2D, "a selected colour mip (scale4 normalises by level 0)");
	p = base;
	p.r.x = 8;
	refused(p, kRenderRect, "render rectangle not at the origin");
	p = base;
	p.r.width = 2561;
	refused(p, kRenderRect, "render rectangle wider than the colour image");
	p = base;
	p.r.height = 0;
	refused(p, kRenderRect, "empty render rectangle");
	p = base;
	SetTexture(p.r.input, 3840, 2160, kRgba16f, 0x100000000ull, 27);
	refused(p, kAliasing, "colour at the output's address");
	p = base;
	SetTexture(p.r.input, 2944, 1656, kRgba16f, 0x200000000ull, 27);
	p.r.width  = 2944;
	p.r.height = 1656;
	refused(p, kRenderTooLarge, "1656p render: above the GTA VI memory cap");
	p = base;
	SetTexture(p.r.output, 7680, 4320, kR11g11b10f, 0x100000000ull);
	refused(p, kOutputTooLarge, "8K output");
	const Verdict s = Assess(false, base.r, &base.e, false, false, true);
	Check(s.linear == kShortPacket && !s.LinearReady(), "no Request: nothing else is judged");
	// Every bit alone blocks the path (the readiness test is the whole word).
	for (uint32_t bit = 1; bit <= kOutputTooLarge; bit <<= 1u) {
		Verdict v;
		v.linear = bit;
		Check(!v.LinearReady() && !v.TemporalReady(), "any linear bit blocks");
	}
}

void TestTemporalReport() {
	const Packet base = Gta1080();
	const auto only = [](const Packet& p, uint32_t bits, const char* what) {
		const Verdict v = AssessGpu(p);
		Check(v.linear == 0, what); // the spatial path is unaffected
		Check(v.temporal == bits, what);
		Check(v.LinearReady() && !v.TemporalReady(), what);
	};
	Packet p = base;
	p.r.flags |= Pssr::kSpatialOnly;
	only(p, kSpatialOnly, "spatial-only flag");
	p = base;
	std::memset(p.r.depth, 0, sizeof(p.r.depth));
	only(p, kNoDepth, "no depth");
	p = base;
	std::memset(p.r.motion, 0, sizeof(p.r.motion));
	only(p, kNoMotion, "no motion");
	p = base;
	SetTexture(p.r.motion, 2560, 1440, kRgba16f, 0x400000000ull, 27);
	only(p, kMotionFormat, "four-channel motion");
	p = base;
	SetTexture(p.r.depth, 2560, 1440, kR8, 0x300000000ull, 27);
	only(p, kDepthFormat, "8-bit depth");
	p = base;
	SetTexture(p.r.depth, 1280, 720, kR32f, 0x300000000ull, 27);
	only(p, kDepthUnusable, "depth short of the render rectangle");
	p = base;
	p.e.issues = Pssr::kMotionInvalid;
	only(p, kMotionUnusable, "motion flagged by the library");
	p = base;
	p.e.present |= Pssr::kHasParticleMask;
	only(p, kOptionalUnused, "a particle mask nothing may take yet");
	p = base;
	p.e.present |= Pssr::kHasPreviousDepth;
	only(p, kOptionalUnused, "a previous depth nothing may take yet");
	p = base;
	SetTexture(p.r.output, 2560, 1440, kR11g11b10f, 0x100000000ull);
	only(p, kOutputNot4K, "1440p output: not HLX's 4K layout");
}

void TestHlxContract() {
	namespace T = NativeUpscaler::Temporal;
	auto usable = [](const Packet& p) { return HlxContract(p.r, p.e, AssessGpu(p)); };
	Packet p = Gta1080();
	Check(ParseMode("hlx-hdr") == Mode::HlxHdr, "explicit HDR choice");
	Check(usable(p) && HlxFlags(p.r) == 0x49, "HDR, inverted, dynamic, finite, no implicit auto exposure");
	Check(HlxFlags(p.r, true) == 0x69, "explicit KHL1 auto-exposure fallback sets 0x20");
	p.r.flags |= Pssr::kReset | Pssr::kAutoExposure;
	p.e.title_flags |= Pssr::kAutoExposure;
	Check(usable(p) && HlxFlags(p.r) == 0x69, "auto exposure requested, reset is per frame");
	p.r.jitter[0] = -0.5f;
	p.r.motion_scale[1] = -1080;
	Check(usable(p), "signed scale and limiting jitter");
	p.r.jitter[0] = NAN;
	Check(!usable(p), "invalid phase");
	p = Gta1080();
	p.r.pre_exposure = 0;
	Check(!usable(p), "not a pre-exposure");
	p = Gta1080();
	p.e.motion_offset[1] = 0.1f;
	Check(!usable(p), "no motion bias mapping");
	p = Gta1080();
	p.e.context_width = 1920;
	Check(!usable(p), "owner size mismatch");
	p = Gta1080();
	p.e.source = 1;
	Check(!usable(p), "wrong library");
	p = Gta1080();
	p.r.motion[0] = p.r.output[0];
	Check(!usable(p), "motion aliases output");
	p = Gta1080();
	p.r.depth[3] ^= 1;
	Check(!usable(p), "depth X swizzle");
	p = Gta1080();
	p.e.present |= Pssr::kHasParticleMask;
	Check(!usable(p), "unknown optional mask semantics");
	p = Gta1080();
	SetTexture(p.r.depth, 1920, 1080, static_cast<uint32_t>(Gpu::BufferFormat::k16UNorm), 0x300000000ull);
	SetTexture(p.r.motion, 1920, 1080, static_cast<uint32_t>(Gpu::BufferFormat::k32_32Float), 0x400000000ull);
	Check(usable(p), "convert through original typed views");
	Check(T::DisplayFlags(0x79, true, true) == 0x158 && T::DisplayFlags(0x179, false, true) == 0x58,
	      "SDR drops HDR and auto exposure, perceptual for FSR only");
	p = Gta1080();
	auto views = [&] { return T::GtaViews(Tex(p.r.input), Tex(p.r.depth), Tex(p.r.motion), Tex(p.r.output), 2560, 1440); };
	Check(!views(), "TAA does not write R11");
	SetTexture(p.r.output, 2560, 1440, kRgba16f, 0x100000000ull);
	Check(views(), "native TAA views");
	p.r.motion[3] ^= 8u;
	Check(!views(), "motion swizzle");
	const T::History h {1, 4, 1920, 1080, 2.0}, next {2, 4, 1920, 1080, 2.033};
	Check(T::History{}.Reset(h, false) && !h.Reset(next, false) && h.Reset(next, true), "start, track and explicit reset");
	const T::History resized {2, 4, 1792, 1008, 2.033}, skipped {3, 4, 1792, 1008, 2.033};
	Check(h.Reset(resized, false), "a new render size starts again");
	Check(!h.Reset(resized, false, true), "but not for an upscaler that follows it");
	Check(h.Reset(resized, true, true) && h.Reset(skipped, false, true), "which still resets for the caller and a gap");
	Check(h.Reset({3,4,1920,1080,2.033}, false) && h.Reset({2,5,1920,1080,2.033}, false), "gap or new owner");
	Check(h.Reset({2,4,2560,1440,2.033}, false) && h.Reset({2,4,1920,1080,2.5}, false), "resize or pause");
	Check(std::fabs(h.FrameMs(next.time) - 33.0) < .001, "elapsed milliseconds");

	// GTA VI per-frame R8 reactive/particle mask contract ([2, 336]).
	Packet m = Gta1080();
	SetTexture(m.r.output, 2560, 1440, kRgba16f, 0x100000000ull);
	uint32_t mask_t[8] {};
	SetTexture(mask_t, 2560, 1440, kR8, 0x500000000ull, 27);
	auto mask_ok = [&] {
		return T::GtaMaskView(Tex(mask_t), Tex(m.r.input), Tex(m.r.depth), Tex(m.r.motion), Tex(m.r.output), 2560, 1440);
	};
	Check(mask_ok(), "valid GTA VI R8 reactive mask");
	uint32_t bad_mask[8] {};
	SetTexture(bad_mask, 2560, 1440, kRgba8, 0x500000000ull, 27);
	Check(!T::GtaMaskView(Tex(bad_mask), Tex(m.r.input), Tex(m.r.depth), Tex(m.r.motion), Tex(m.r.output), 2560, 1440), "mask must be R8");
	SetTexture(bad_mask, 1920, 1080, kR8, 0x500000000ull, 27);
	Check(!T::GtaMaskView(Tex(bad_mask), Tex(m.r.input), Tex(m.r.depth), Tex(m.r.motion), Tex(m.r.output), 2560, 1440), "mask must match render size");
	SetTexture(bad_mask, 2560, 1440, kR8, 0x200000000ull, 27);
	Check(!T::GtaMaskView(Tex(bad_mask), Tex(m.r.input), Tex(m.r.depth), Tex(m.r.motion), Tex(m.r.output), 2560, 1440), "mask must not alias color");
	SetTexture(bad_mask, 2560, 1440, kR8, 0x100000000ull, 27);
	Check(!T::GtaMaskView(Tex(bad_mask), Tex(m.r.input), Tex(m.r.depth), Tex(m.r.motion), Tex(m.r.output), 2560, 1440), "mask must not alias output");
	SetTexture(bad_mask, 2560, 1440, kR8, 0x500000000ull, 27);
	bad_mask[3] ^= 1u; // wrong DstSelX
	Check(!T::GtaMaskView(Tex(bad_mask), Tex(m.r.input), Tex(m.r.depth), Tex(m.r.motion), Tex(m.r.output), 2560, 1440), "mask must read X from R");

	// Live reversed-Z projection matrix extraction (exact values captured from GTA VI TAA block [2, 656, 0] dw 16..31).
	float gta_proj[16] {};
	gta_proj[0]  = 3.515013f;      // m00 = cot(fovY/2) / (16/9)
	gta_proj[5]  = 6.248912f;      // m11 = cot(fovY/2)
	gta_proj[8]  = 0.0001953125f;  // m20 = jitter X
	gta_proj[9]  = 0.0002400548f;  // m21 = jitter Y
	gta_proj[10] = 1.500023e-05f;  // m22 = near / (far - near)
	gta_proj[11] = -1.0f;          // m23 = -1 (RH)
	gta_proj[14] = 0.1500023f;     // m32 = near * far / (far - near)
	T::CameraPlanes cam {};
	Check(T::ExtractReversedZCamera(gta_proj, 1920, 1080, &cam), "extracts live GTA VI projection");
	Check(!cam.infinite && std::fabs(cam.near_plane - 0.15f) < 1e-4f, "exact 0.15 m near plane");
	Check(std::fabs(cam.far_plane - 10000.0f) < 1.0f, "exact 10000 m far plane");
	Check(std::fabs(cam.fov_y - 2.0f * std::atan(1.0f / 6.248912f)) < 1e-5f, "exact vertical FOV");

	float out_near = 0, out_far = 0, out_fov = 0;
	T::ApplyCameraPlanes(cam, T::kInverted | T::kInfinite | T::kDynamic, &out_near, &out_far, &out_fov);
	Check(out_near == 1e30f && std::fabs(out_far - 0.15f) < 1e-4f && std::fabs(out_fov - cam.fov_y) < 1e-6f,
	      "reversed-infinite convention sets near=1e30, far=near_plane");
	T::ApplyCameraPlanes(cam, T::kInverted | T::kDynamic, &out_near, &out_far, &out_fov);
	Check(std::fabs(out_near - 10000.0f) < 1.0f && std::fabs(out_far - 0.15f) < 1e-4f,
	      "reversed-finite convention sets near=far_plane, far=near_plane");
	T::ApplyCameraPlanes(cam, T::kDynamic, &out_near, &out_far, &out_fov);
	Check(std::fabs(out_near - 0.15f) < 1e-4f && std::fabs(out_far - 10000.0f) < 1.0f,
	      "forward-finite convention preserves near/far");

	// Infinite reversed-Z projection (m22 = 0, m32 = near).
	float inf_proj[16] {};
	inf_proj[0] = 0.9f; inf_proj[5] = 1.6f; inf_proj[10] = 0.0f; inf_proj[11] = -1.0f; inf_proj[14] = 0.25f;
	Check(T::ExtractReversedZCamera(inf_proj, 1920, 1080, &cam) && cam.infinite && std::fabs(cam.near_plane - 0.25f) < 1e-5f,
	      "infinite reversed-Z extraction");

	// Reject malformed / non-projection matrices.
	float bad_proj[16];
	std::memcpy(bad_proj, gta_proj, sizeof(bad_proj));
	bad_proj[11] = 1.0f;
	Check(!T::ExtractReversedZCamera(bad_proj, 1920, 1080, &cam), "rejects non-RH m23");
	std::memcpy(bad_proj, gta_proj, sizeof(bad_proj));
	bad_proj[15] = 1.0f;
	Check(!T::ExtractReversedZCamera(bad_proj, 1920, 1080, &cam), "rejects non-zero m33 (ortho/identity)");
	std::memcpy(bad_proj, gta_proj, sizeof(bad_proj));
	bad_proj[0] = 6.248912f; // aspect 1.0 instead of 16:9
	Check(!T::ExtractReversedZCamera(bad_proj, 1920, 1080, &cam), "rejects aspect ratio mismatch");
	std::memcpy(bad_proj, gta_proj, sizeof(bad_proj));
	bad_proj[14] = -0.15f;
	Check(!T::ExtractReversedZCamera(bad_proj, 1920, 1080, &cam), "rejects negative m32");
	std::memcpy(bad_proj, gta_proj, sizeof(bad_proj));
	bad_proj[5] = NAN;
	Check(!T::ExtractReversedZCamera(bad_proj, 1920, 1080, &cam), "rejects NaN");
}

void TestModeAndLogGate() {
	Check(ParseMode(nullptr) == Mode::Off && ParseMode("0") == Mode::Off && ParseMode("hlx") == Mode::Off, "unset/unknown: off");
	Check(ParseMode("probe") == Mode::Probe && ParseMode("linear") == Mode::Linear, "probe, linear");
	Check(std::strcmp(ModeName(Mode::Linear), "linear") == 0, "mode name");

	LogGate g;
	int logged = 0;
	for (int i = 0; i < 900; i++) logged += g.Take(42) ? 1 : 0;
	Check(logged == 8 + 3, "same kind: the first 8, then the 300th, 600th and 900th");
	Check(g.Take(42) == false, "901st: not logged");
	Check(g.Take(43) == true, "a new kind is logged at once");
	Check(g.Take(43) == false, "and not again");
	const Packet p = Gta1080();
	Packet q = p;
	q.r.flags |= Pssr::kReset;
	Check(Kind(p.r, &p.e, AssessGpu(p)) == Kind(q.r, &q.e, AssessGpu(q)), "a reset does not make a new kind");
	q.r.width = 1280;
	Check(Kind(p.r, &p.e, AssessGpu(p)) != Kind(q.r, &q.e, AssessGpu(q)), "a new render size does");
}

void TestPerceptualBridge() {
	const Packet p = Gta1080();
	namespace T    = NativeUpscaler::Temporal;
	Check(HlxFlags(p.r, false, false) == (T::kDynamic | T::kHdr | T::kInverted), "default HDR flags unchanged");
	Check(HlxFlags(p.r, true, false) == (T::kDynamic | T::kHdr | T::kInverted | T::kAutoExposure), "auto-exposure flag preserved");
	Check(HlxFlags(p.r, true, true) == (T::kDynamic | T::kInverted), "perceptual bridge clears HDR and AutoExposure");
	Check(SafeExposure(0.0f) == 1.0f && SafeExposure(-2.0f) == 1.0f && SafeExposure(NAN) == 1.0f && SafeExposure(1e7f) == 1.0f,
	      "invalid exposure falls back to 1.0");
	Check(std::fabs(SafeExposure(0.009145f) - 0.009145f) < 1e-7f && std::fabs(SafeExposure(173.0f) - 173.0f) < 1e-5f,
	      "valid noon and evening exposures preserved");
	// Round-trip accuracy across evening (exp=173), sunset (exp=3.2), and noon (exp=0.009145).
	const float cases[][2] = {{0.0009f, 173.0f}, {0.02f, 173.0f}, {0.1f, 3.2f}, {17.4f, 0.009145f}, {88.1f, 0.009145f}};
	for (const auto& kv: cases) {
		const float y = PerceptualForward(kv[0], kv[1]);
		const float r = PerceptualInverse(y, kv[1]);
		Check(y >= 0.0f && y < 1.0f, "forward output strictly in [0, 1)");
		Check(std::fabs(r - kv[0]) / std::max(kv[0], 1e-5f) < 1e-3f, "perceptual round-trip within 0.1%");
	}
	Check(PerceptualForward(-5.0f, 1.0f) == 0.0f && PerceptualForward(NAN, 1.0f) == 0.0f, "forward clamps negative and NaN to 0");
	Check(PerceptualInverse(-1.0f, 1.0f) == 0.0f && PerceptualInverse(NAN, 1.0f) == 0.0f, "inverse clamps negative and NaN to 0");
	const float hi = PerceptualInverse(1.5f, 0.001f);
	Check(std::isfinite(hi) && hi <= 65504.0f && hi > 0.0f, "inverse clamps overshoot safely within finite FP16");
}

void TestPssrGuideFusion() {
	namespace G = NativeUpscaler::FrameGenGuard;
	// PSSR mode 5 uses raw device depth (linear=false, format=22) and motion (format=29):
	// factor=1 render-res guides fuse FG + HLX depth/motion into one hlx_fg_guides.s dispatch.
	Check(G::CanShareGuides(1, false, 1920, 1080, 1920, 1080, 1920, 1080, 22, 1920, 1080, 29),
	      "PSSR 1080p factor-1 guides fuse with HLX");
	Check(G::CanShareGuides(1, false, 2304, 1296, 2304, 1296, 2560, 1440, 22, 2560, 1440, 29),
	      "PSSR 1296p dynamic render inside 1440p pool fuses with HLX");
	Check(G::CanShareGuides(1, false, 2560, 1440, 2560, 1440, 2560, 1440, 22, 2560, 1440, 29),
	      "PSSR 1440p factor-1 guides fuse with HLX");
	// Refusals: downsampled guides, linear depth conversion, undersized HLX pool, or wrong formats.
	Check(!G::CanShareGuides(2, false, 2560, 1440, 2560, 1440, 2560, 1440, 22, 2560, 1440, 29),
	      "downsampled guides never fuse");
	Check(!G::CanShareGuides(1, true, 1920, 1080, 1920, 1080, 1920, 1080, 22, 1920, 1080, 29),
	      "linearized depth conversion never fuses");
	Check(!G::CanShareGuides(1, false, 1920, 1080, 1920, 1080, 1280, 720, 22, 1920, 1080, 29),
	      "undersized HLX depth region refuses fusion");
	Check(!G::CanShareGuides(1, false, 1920, 1080, 1920, 1080, 1920, 1080, 22, 1920, 1080, 71),
	      "non-RG16F motion format refuses fusion");
}

} // namespace

int main() {
	TestExposureLayout();
	TestCapturedViews();
	TestBaseTitles();
	TestBaseLive();
	TestReference();
	TestLinearRefusals();
	TestTemporalReport();
	TestHlxContract();
	TestModeAndLogGate();
	TestPerceptualBridge();
	TestPssrGuideFusion();
	std::printf("NativeGpuPssrBridgeTests: %d checks passed\n", g_checks);
	return 0;
}
