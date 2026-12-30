// PSSR packets on the native path (picture/adapters/pssr/packetCheck.h) and the base console's way to them (loader/pssrUnlock.h): which packets
// plain scaling and an upscaler take, and how often a packet is logged. Pure, so it runs everywhere. The reference packet is the one that
// PPSA38500 01.002.001's Pro console path would send at a 1080p render size (its static stores: output 4K, colour/depth/motion slots filled,
// no particle mask, flags 1) with the image formats libPsml requires (11_11_10 float output, standard 256B).
#include "graphics/picture/adapters/pssr/packetCheck.h"
#include "loader/pssrUnlockFile.h"
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <cmath>
#include <initializer_list>

using namespace Picture::Adapters::Pssr;
namespace Pssr = Libs::Graphics::Pssr;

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
Packet Ppsa38500At1080() {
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
// The loader's session as picture/run/pssrRoute.cpp hands it on.
BaseSession Session() {
	const auto* u = Loader::PssrUnlock::Active();
	if (u == nullptr) return {};
	return {.on = true, .own_render_size = Loader::PssrUnlock::DynamicInputs(), .output = {u->title->output_w, u->title->output_h},
	        .render_size_ok = Loader::PssrUnlock::SessionRenderSizeOk};
}
Verdict Assess(bool parsed, const Request& r, const Extension* e, bool compute, bool cond, bool barrier, bool base = false) {
	BaseSession session = Session();
	session.on          = base;
	return Assess(parsed ? &r : nullptr, e, {compute, cond, barrier}, {}, session);
}
Verdict AssessGpu(const Packet& p, bool ext = true) { return Assess(true, p.r, ext ? &p.e : nullptr, false, false, true); }

void TestReference() {
	const Packet p = Ppsa38500At1080();
	const Verdict v = AssessGpu(p);
	Check(v.linear == 0, "the PPSA38500 reference packet passes the linear checks");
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
	const Packet base = Ppsa38500At1080();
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
	refused(p, kRenderTooLarge, "1656p render: above the PPSA38500 memory cap");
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
	const Packet base = Ppsa38500At1080();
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

void TestUpscalerContract() {
	namespace T = Picture::Upscale;
	auto usable = [](const Packet& p) { return UpscalerContract(p.r, p.e, AssessGpu(p)); };
	Packet p = Ppsa38500At1080();
	Check(usable(p) && UpscalerFlags(p.r, false) == 0x49, "HDR, inverted, dynamic, finite, no implicit auto exposure");
	p.r.flags |= Pssr::kReset | Pssr::kAutoExposure;
	p.e.title_flags |= Pssr::kAutoExposure;
	Check(usable(p) && UpscalerFlags(p.r, false) == 0x69, "auto exposure requested, reset is per frame");
	p.r.jitter[0] = -0.5f;
	p.r.motion_scale[1] = -1080;
	Check(usable(p), "signed scale and limiting jitter");
	p.r.jitter[0] = NAN;
	Check(!usable(p), "invalid phase");
	p = Ppsa38500At1080();
	p.r.pre_exposure = 0;
	Check(!usable(p), "not a pre-exposure");
	p = Ppsa38500At1080();
	p.e.motion_offset[1] = 0.1f;
	Check(!usable(p), "no motion bias mapping");
	p = Ppsa38500At1080();
	p.e.context_width = 1920;
	Check(!usable(p), "owner size mismatch");
	p = Ppsa38500At1080();
	p.e.source = 1;
	Check(!usable(p), "wrong library");
	p = Ppsa38500At1080();
	p.r.motion[0] = p.r.output[0];
	Check(!usable(p), "motion aliases output");
	p = Ppsa38500At1080();
	p.r.depth[3] ^= 1;
	Check(!usable(p), "depth X swizzle");
	p = Ppsa38500At1080();
	p.e.present |= Pssr::kHasParticleMask;
	Check(!usable(p), "unknown optional mask semantics");
	p = Ppsa38500At1080();
	SetTexture(p.r.depth, 1920, 1080, static_cast<uint32_t>(Prospero::BufferFormat::k16UNorm), 0x300000000ull);
	SetTexture(p.r.motion, 1920, 1080, static_cast<uint32_t>(Prospero::BufferFormat::k32_32Float), 0x400000000ull);
	Check(usable(p), "convert through original typed views");
	Check(T::DisplayFlags(0x79, true) == 0x158 && T::DisplayFlags(0x179, false) == 0x58,
	      "SDR drops HDR and auto exposure, perceptual for FSR only");
	p = Ppsa38500At1080();
	auto views = [&] { return Picture::Adapters::ExactViews({71, 22, 29, 71}, Tex(p.r.input), Tex(p.r.depth), Tex(p.r.motion), Tex(p.r.output), {2560, 1440}); };
	Check(!views(), "TAA does not write R11");
	SetTexture(p.r.output, 2560, 1440, kRgba16f, 0x100000000ull);
	Check(views(), "native TAA views");
	p.r.motion[3] ^= 8u;
	Check(!views(), "motion swizzle");
	const Picture::Adapters::History h {1, 4, 1920, 1080, 2.0}, next {2, 4, 1920, 1080, 2.033};
	Check(Picture::Adapters::History{}.Reset(h, false) && !h.Reset(next, false) && h.Reset(next, true), "start, track and explicit reset");
	Check(h.Reset({3,4,1920,1080,2.033}, false) && h.Reset({2,5,1920,1080,2.033}, false), "gap or new owner");
	Check(h.Reset({2,4,2560,1440,2.033}, false) && h.Reset({2,4,1920,1080,2.5}, false), "resize or pause");
	Check(std::fabs(h.FrameMs(next.time) - 33.0) < .001, "elapsed milliseconds");
}

void TestModeAndLogGate() {
	Check(std::strcmp(ModeName(Mode::Linear), "linear") == 0, "mode name");

	LogGate g;
	int logged = 0;
	for (int i = 0; i < 900; i++) logged += g.Take(42) ? 1 : 0;
	Check(logged == 8 + 3, "same kind: the first 8, then the 300th, 600th and 900th");
	Check(g.Take(42) == false, "901st: not logged");
	Check(g.Take(43) == true, "a new kind is logged at once");
	Check(g.Take(43) == false, "and not again");
	const Packet p = Ppsa38500At1080();
	Packet q = p;
	q.r.flags |= Pssr::kReset;
	Check(Kind(p.r, &p.e, AssessGpu(p)) == Kind(q.r, &q.e, AssessGpu(q)), "a reset does not make a new kind");
	q.r.width = 1280;
	Check(Kind(p.r, &p.e, AssessGpu(p)) != Kind(q.r, &q.e, AssessGpu(q)), "a new render size does");
}


// The files of those executables (loader/pssrUnlockFile.h): every shipped one can be used and is found by its name; with any one field missing or
// of another kind none is, and the reason names the field.
void TestPssrFiles() {
	namespace U = Loader::PssrUnlock;
	using Json  = nlohmann::json;
	int seen    = 0;
	for (const auto& e: std::filesystem::directory_iterator(KYTY_TITLE_PROFILES)) {
		const std::string name = e.path().filename().string();
		if (!name.ends_with(".pssr.json")) continue;
		seen++;
		const auto entry = U::ReadEntry(e.path());
		if (entry.title == nullptr) std::fprintf(stderr, "%s: %s\n", name.c_str(), entry.problem.c_str());
		Check(entry.title != nullptr && entry.problem.empty() && name == entry.title->title_id + "-" + entry.title->app_ver + ".pssr.json", "a shipped file");
		Check(U::Find(entry.title->title_id.c_str(), entry.title->app_ver.c_str()) != nullptr, "is found");

		const std::string path = std::filesystem::temp_directory_path() / ("kyty-pssr-" + std::to_string(getpid()) + ".json");
		std::ifstream     in(e.path());
		const Json        good = Json::parse(in, nullptr, false);
		const auto        read = [&](const Json& doc) {
            std::ofstream(path) << doc.dump();
            return U::ReadEntry(path);
		};
		Check(read(good).title != nullptr, "the same, written again");
		for (const auto& [key, value]: good.items()) {
			if (key == "note") continue;
			Json without = good, other = good;
			if (key == "auto_exposure") { // (may be left out)
				other[key] = 1;
				Check(read(other).title == nullptr, key.c_str());
				continue;
			}
			without.erase(key);
			other[key] = value.is_boolean() ? Json(1) : Json(true);
			for (const auto& bad: {read(without), read(other)}) Check(bad.title == nullptr && !bad.problem.empty(), key.c_str());
			if (!value.is_object()) continue;
			for (const auto& [inner, _]: value.items()) {
				Json less = good;
				less[key].erase(inner);
				const auto bad = read(less);
				Check(bad.title == nullptr && bad.problem.find("\"" + inner + "\"") != std::string::npos, inner.c_str());
			}
		}
		Json out           = good; // an address outside the code, a patch of another length
		out["unchanged"][0]["at"] = good["code_bytes"];
		Check(read(out).title == nullptr, "outside the code");
		if (good.contains("patches")) {
			out = good, out["patches"][0]["to"] = "90";
			Check(read(out).title == nullptr, "a patch longer than what it replaces");
		} else {
			out = good, out["compares"][3] = "62e5ef3";
			Check(read(out).title == nullptr, "an address without 0x");
			out = good, out["scale_load"]["resume"] = "0x1000";
			Check(read(out).title == nullptr, "a scale load that cannot reach its resume");
		}
		std::ofstream(path) << "{";
		Check(U::ReadEntry(path).problem == "it is not a JSON object", "a file cut short");
		std::filesystem::remove(path);
	}
	Check(seen >= 3, "the shipped files");
	std::string problem = "x";
	Check(U::Find("PPSA00000", "01.000.000", &problem) == nullptr && problem.empty(), "no file is no problem");
}

// loader/pssrUnlock.h (KYTY_PSSR_BASE): the pure parts of the base-console PSSR path's installer.
void TestPssrUnlock() {
	namespace U = Loader::PssrUnlock;
	const U::Title* t = U::Find("PPSA38500", "01.002.001");
	Check(t != nullptr && U::Find("PPSA38500", "01.002.000") == nullptr && U::Find("PPSA07631", "01.002.001") == nullptr,
	      "PPSA38500 01.002.001 only (PPSA07631 01.005.002 has its own entry)");
	Check(t->sites.size() == 22 && t->shared_blocks == 123 && t->context_blocks == 32, "David's 22 sites and block counts");
	// 01.003.001 is an entry of its own with the same shape; 01.002.001's values are as before.
	const U::Title* t3 = U::Find("PPSA38500", "01.003.001");
	Check(t3 != nullptr && t3 != t && t3->sites.size() == t->sites.size() && t3->intact.size() == t->intact.size() &&
	          t3->scale_site == t3->intact[0].rva && t3->scale_resume == t3->intact[1].rva &&
	          t3->scale_resume - t3->scale_site == t->scale_resume - t->scale_site && t3->pool_pages == t->pool_pages &&
	          t3->support_bit == t->support_bit && t3->mode_value == t->mode_value && t3->render_h == t3->render_w + 4,
	      "PPSA38500 01.003.001: the same shape at its own addresses");
	Check(t->text_filesz == 0x8f692dc && t->soc == 0xe0e7650 && t->sites[0] == 0x62e5ef3 && t->sites[21] == 0x642b77a &&
	          t->scale_site == 0x62e6bc5 && t->scale_resume == 0x62e6c07 && t->pool == 0xe3d1f20,
	      "PPSA38500 01.002.001: the entry as before");
	for (size_t i = 0; t3 != nullptr && i < t3->sites.size(); i++) {
		Check(t3->sites[i] + 7 < t3->text_filesz && t3->soc < t3->min_mapped, "01.003.001: a site inside the code, the SoC byte inside the image");
	}
	// cmp byte [rip+disp], 1 at an RVA whose operand is the SoC byte
	uint8_t       cmp[7]  = {0x80, 0x3d, 0, 0, 0, 0, 1};
	const int32_t disp    = static_cast<int32_t>(t->soc) - static_cast<int32_t>(t->sites[0]) - 7;
	std::memcpy(cmp + 2, &disp, 4);
	Check(U::SiteMatches(cmp, t->sites[0], t->soc), "a site compare");
	Check(!U::SiteMatches(cmp, t->sites[0] + 1, t->soc), "the same bytes at another RVA point elsewhere");
	cmp[6] = 0;
	Check(!U::SiteMatches(cmp, t->sites[0], t->soc), "a compare with 0 is not a site (already changed, or another compare)");
	// The scale load: David's bytes (movabs rax; vmovss xmm0, [rax]; jmp +0x32 to 0x62e6c07)
	std::array<uint8_t, 16> code {};
	Check(U::ScaleLoad(0x1122334455667788ull, t->scale_site, t->scale_resume, &code), "the resume is in rel8 reach");
	const uint8_t want[16] = {0x48, 0xb8, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0xc5, 0xfa, 0x10, 0x00, 0xeb, 0x32};
	Check(std::memcmp(code.data(), want, 16) == 0, "scale load bytes as David's");
	Check(!U::ScaleLoad(0, 0x1000, 0x2000, &code), "a resume out of reach is refused");
	// The render height: Render resolution, else the HLX preset, else 1080p; 720..1440
	Check(U::RenderHeight(*t, nullptr, 0, 0) == 1080, "default 1080p (David's Performance)");
	Check(U::RenderHeight(*t, "performance", 0, 0) == 1080 && U::RenderHeight(*t, "quality", 0, 0) == 1440 &&
	          U::RenderHeight(*t, "balanced", 0, 0) == 1270 && U::RenderHeight(*t, "ultra_performance", 0, 0) == 720,
	      "HLX presets by their ratio at 2160");
	Check(U::RenderHeight(*t, "dlaa", 0, 0) == 1440 && U::RenderHeight(*t, "ultra_quality", 0, 0) == 1440,
	      "above 1440p is clamped (the title's pool)");
	Check(U::RenderHeight(*t, "quality", 900, 0) == 900, "a Fixed Render resolution wins over the preset");
	Check(U::RenderHeight(*t, nullptr, 0, 75) == 1080 && U::RenderHeight(*t, nullptr, 0, 50) == 720,
	      "Scale is a percent of the base console's 1440p");
	Check(U::RenderHeight(*t, nullptr, 540, 0) == 720, "below 720p is clamped");
	for (uint32_t h: {720u, 900u, 1080u, 1270u, 1296u, 1440u}) {
		const float s = U::ScaleFor(*t, h);
		Check(static_cast<uint32_t>(s * 2160.0f) == h || static_cast<uint32_t>(s * 2160.0f) + 1 == h, "scale gives the height back");
	}
	Check(U::RenderSizeOk(*t, 1920, 1080) && U::RenderSizeOk(*t, 1280, 720) && U::RenderSizeOk(*t, 2560, 1440),
	      "720p..1440p 16:9");
	Check(!U::RenderSizeOk(*t, 2944, 1656) && !U::RenderSizeOk(*t, 960, 540) && !U::RenderSizeOk(*t, 1920, 1440),
	      "outside the range or the aspect");
	// The renderer's state at a PSSR stage
	U::Renderer st {0, 0x30, 5, 1920, 1080, 3840, 2160, 3840, 2160, 0x2d80};
	Check(U::Ready(*t, st, 1080), "base console, PSSR mode, the chosen size, 4K post chain, the pool");
	Check(!U::Ready(*t, st, 1440), "another size than asked for");
	st.soc = 1;
	Check(!U::Ready(*t, st, 1080), "a Pro SoC");
	st.soc  = 0;
	st.mode = 6;
	Check(!U::Ready(*t, st, 1080), "not the PSSR mode");
	st.mode   = 5;
	st.post_w = 1920;
	Check(!U::Ready(*t, st, 1080), "a smaller post chain");
	// The library's blocks inside the title's direct memory (any size, not a fixed 12800 MiB)
	struct Block {
		uint64_t offset, size;
	} blocks[] = {{0, U::kBlock}, {U::kBlock, U::kBlock}};
	Check(U::Contiguous(blocks, 2, 2, 12000 * U::kMiB), "two contiguous blocks");
	Check(!U::Contiguous(blocks, 2, 3, 12000 * U::kMiB), "another count than the title's");
	blocks[1].offset *= 2;
	Check(!U::Contiguous(blocks, 2, 2, 12000 * U::kMiB), "a hole");
	blocks[0].offset = 12000 * U::kMiB - U::kBlock;
	blocks[1].offset = 12000 * U::kMiB;
	Check(!U::Contiguous(blocks, 2, 2, 12000 * U::kMiB), "past the direct memory");
	Check(U::Contiguous(blocks, 2, 2, 12800 * U::kMiB), "inside a larger direct memory");
	Check(!U::Enabled() && U::SharedBlocks() == 0 && !U::AcceptsOutput(3840, 2160), "nothing active without the installer");
}

// loader/pssrUnlock.h's second kind of entry (PPSA07631 01.005.002, 2026-12-20): one byte patch at the PSSR plugin's
// start, the title's own dynamic resolution, the library's blocks one by one.
void TestPssrUnlockSaros() {
	namespace U = Loader::PssrUnlock;
	const U::Title* t = U::Find("PPSA07631", "01.005.002");
	Check(t != nullptr && U::Find("PPSA07631", "01.005.001") == nullptr, "PPSA07631 01.005.002 only");
	Check(t->sites.empty() && t->patches.size() == 1 && t->title_render_size && t->blocks_apart && t->scale_site == 0,
	      "patches, no compare sites or scale load");
	Check(t->shared_blocks == 123 && t->context_blocks == 32 && t->output_w == 3840 && t->output_h == 2160, "blocks and output");
	const auto& pt = t->patches[0];
	Check(pt.rva == 0xc68a53 && pt.len == 5, "the call at the plugin's start");
	const uint8_t call[8] = {0xe8, 0xcc, 0x05, 0x00, 0x00, 0x84, 0xc0, 0x75}; // call 0xc69024; test al, al; jne
	Check(U::PatchMatches(call, pt), "the shipped call matches");
	const uint8_t mov[5] = {0xb0, 0x01, 0x0f, 0x1f, 0x00}; // mov al, 1; nop dword [rax]
	Check(std::memcmp(pt.to, mov, 5) == 0 && !U::PatchMatches(mov, pt), "the patch's bytes; an already patched site does not match");
	uint8_t other[8];
	std::memcpy(other, call, 8);
	other[1] = 0xcd;
	Check(!U::PatchMatches(other, pt), "a call elsewhere does not match");
	U::Title::Patch empty {};
	Check(!U::PatchMatches(call, empty), "a zero-length patch never matches");
	// No renderer state: any state is ready (each dispatch's size is checked by the bridge)
	Check(U::Ready(*t, U::Renderer {}, 0) && U::Ready(*t, U::Renderer {1, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 1080), "no renderer state");
	// The dynamic resolution's sizes: 41.666 % .. 60 % of 4K, any floor or Fixed the rows allow, 16:9 within a pixel
	Check(U::RenderSizeOk(*t, 1600, 900) && U::RenderSizeOk(*t, 2304, 1296) && U::RenderSizeOk(*t, 1744, 981) &&
	          U::RenderSizeOk(*t, 640, 360) && U::RenderSizeOk(*t, 3840, 2160),
	      "360p..2160p at 16:9");
	Check(U::RenderSizeOk(*t, 1745, 981) && !U::RenderSizeOk(*t, 1750, 981) && !U::RenderSizeOk(*t, 600, 338), "aspect, range");
	// Blocks one by one
	struct Block {
		uint64_t offset, size;
	} b[] = {{10 * U::kBlock, U::kBlock}, {3 * U::kBlock, U::kBlock}, {7 * U::kBlock, U::kBlock}};
	Check(U::Apart(b, 3, 3, 12000 * U::kMiB), "three blocks anywhere, in any order");
	Check(!U::Apart(b, 3, 2, 12000 * U::kMiB) && !U::Apart(b, 2, 3, 12000 * U::kMiB), "another count");
	const uint64_t shared[] = {7 * U::kBlock};
	Check(!U::Apart(b, 3, 3, 12000 * U::kMiB, shared, 1), "a block the shared resources hold");
	b[2].offset = 3 * U::kBlock;
	Check(!U::Apart(b, 3, 3, 12000 * U::kMiB), "the same block twice");
	b[2].offset = 7 * U::kBlock + 4096;
	Check(!U::Apart(b, 3, 3, 12000 * U::kMiB), "a misaligned block");
	b[2].offset = 12000 * U::kMiB - U::kBlock;
	Check(U::Apart(b, 3, 3, 12000 * U::kMiB), "the last block of the direct memory");
	b[2].offset = 12000 * U::kMiB;
	Check(!U::Apart(b, 3, 3, 12000 * U::kMiB), "past the direct memory");
	b[2]        = {7 * U::kBlock, U::kBlock / 2};
	Check(!U::Apart(b, 3, 3, 12000 * U::kMiB), "a half block");
	Check(!U::Apart(static_cast<const Block*>(nullptr), 0, 0, 12000 * U::kMiB), "no blocks");

	// A session: the inputs may be larger images than the frame's size (the dynamic resolution's buffers are at its
	// largest size); the frame's size moves within the range without a new session.
	Check(!U::DynamicInputs() && !U::OwnsScale() && !U::BlocksApart(), "nothing active without the installer");
	static uint32_t max_w = 2304, max_h = 1296;
	static const U::Session saros {0, t, 0, 0, 12000 * U::kMiB, nullptr, nullptr, [](uint32_t* w, uint32_t* h) {
		                               *w = max_w;
		                               *h = max_h;
	                               }};
	U::g_active.store(&saros);
	uint32_t mw = 0, mh = 0;
	U::MaxRender(&mw, &mh);
	Check(U::DynamicInputs() && !U::OwnsScale() && U::BlocksApart() && mw == 2304 && mh == 1296, "the session's kind and range");
	max_w = 5000;
	max_h = 2400;
	U::MaxRender(&mw, &mh);
	Check(mw == 3840 && mh == 2160, "the range is kept within the output");
	max_w = 2304;
	max_h = 1296;
	Check(U::SetLiveHeight(1080) == 0 && U::g_scale == 0.5f, "no live scale: the title's own resolution");
	Packet p = Ppsa38500At1080(); // (the PSSR library's contract: the same formats on every title)
	p.e.dispatch_id = p.e.context_generation = 1;
	p.r.width  = 1600;
	p.r.height = 900;
	SetTexture(p.r.output, 3840, 2160, kRgba16f, 0x100000000ull, 27);
	SetTexture(p.r.input, 2304, 1296, kRgba16f, 0x200000000ull, 27);
	SetTexture(p.r.depth, 2304, 1296, kR32f, 0x300000000ull, 24);
	SetTexture(p.r.motion, 2304, 1296, kRg16f, 0x400000000ull, 27);
	SetTexture(p.r.exposure, 1, 1, 77, 0x500000000ull);
	p.r.depth[6] = p.r.motion[6] = 1u << 21u;
	p.r.depth[3]  = (p.r.depth[3] & ~4095u) | 516;
	p.r.motion[3] = (p.r.motion[3] & ~4095u) | 556;
	const auto assess = [&] { return Assess(true, p.r, &p.e, false, false, true, true); };
	Check(BaseConsoleViews(p.r, p.e, Session()) && assess().LinearReady(), "a 1600x900 frame in 2304x1296 images");
	p.r.width  = 2304;
	p.r.height = 1296;
	Check(BaseConsoleViews(p.r, p.e, Session()), "the frame at the images' size");
	p.r.width  = 2320;
	p.r.height = 1305;
	Check(!BaseConsoleViews(p.r, p.e, Session()), "a frame larger than its images");
	p.r.width  = 1600;
	p.r.height = 900;
	SetTexture(p.r.output, 2304, 1296, kRgba16f, 0x100000000ull, 27);
	Check(!BaseConsoleViews(p.r, p.e, Session()), "the output stays exactly the context's 4K");
	SetTexture(p.r.output, 3840, 2160, kRgba16f, 0x100000000ull, 27);
	static const U::Session ppsa38500 {0, U::Find("PPSA38500", "01.002.001"), 1920, 1080, 12800 * U::kMiB, nullptr};
	U::g_active.store(&ppsa38500);
	Check(U::AcceptsOutput(3840, 2160) && !U::AcceptsOutput(2560, 1440), "fixed contexts require the exact output");
	Check(!U::DynamicInputs() && U::OwnsScale() && !BaseConsoleViews(p.r, p.e, Session()), "the other kind of entry keeps exact sizes");
	U::g_active.store(nullptr);
	// The packet as Saros sends it (run ip-sp-pf4-192540): libPsml's standard output (11_11_10, standard tiling), an
	// R11G11B10F colour, an infinite far plane (issues kNonFiniteDepthRange).
	Packet q = Ppsa38500At1080();
	q.e.dispatch_id = q.e.context_generation = 1;
	SetTexture(q.r.output, 3840, 2160, kR11g11b10f, 0x100000000ull, 1);
	SetTexture(q.r.input, 1920, 1080, kR11g11b10f, 0x200000000ull, 27);
	q.e.present |= Libs::Graphics::Pssr::kHasDepthRange;
	q.e.depth_range[0] = 10.0f;
	q.e.depth_range[1] = INFINITY;
	q.e.issues |= Libs::Graphics::Pssr::kNonFiniteDepthRange;
	const auto qv = Assess(true, q.r, &q.e, false, false, true, true);
	Check(qv.LinearReady(), "the standard output takes the spatial write on the base path");
	Check(InfiniteFar(q.e), "an infinite far plane");
	q.e.depth_range[1] = NAN;
	Check(!InfiniteFar(q.e) && !UpscalerContract(q.r, q.e, qv), "a NaN far plane is no infinite one");
	q.e.depth_range[1] = 10000.0f;
	Check(!InfiniteFar(q.e), "a finite far plane");
}

// The base-console path's views (David's ff960df01 / 1c53e545a test, with the session's render range).
void TestBaseViews() {
	namespace U = Loader::PssrUnlock;
	Packet p = Ppsa38500At1080();
	p.e.dispatch_id = p.e.context_generation = 1;
	SetTexture(p.r.output, 3840, 2160, kRgba16f, 0x100000000ull, 27);
	SetTexture(p.r.input, 1920, 1080, kRgba16f, 0x200000000ull, 27);
	SetTexture(p.r.depth, 1920, 1080, kR32f, 0x300000000ull, 24);
	SetTexture(p.r.motion, 1920, 1080, kRg16f, 0x400000000ull, 27);
	SetTexture(p.r.exposure, 1, 1, 77, 0x500000000ull);
	p.r.depth[6] = p.r.motion[6] = 1u << 21u;
	p.r.depth[3]  = (p.r.depth[3] & ~4095u) | 516;
	p.r.motion[3] = (p.r.motion[3] & ~4095u) | 556;
	p.e.present |= Pssr::kHasDepthRange;
	p.e.depth_range[0] = 0.15f;
	p.e.depth_range[1] = 10000;
	float proj[16] {};
	proj[5]  = 6.249f;
	proj[0]  = proj[5] * 9 / 16;
	proj[8]  = 0.09375f / 960;
	proj[9]  = -0.0185185671f / 540;
	proj[10] = 0.15f / (10000 - 0.15f);
	proj[11] = -1;
	proj[14] = proj[10] * 10000;
	p.r.jitter[0] = -0.09375f;
	p.r.jitter[1] = -0.0185185671f;
	Picture::Upscale::CameraPlanes camera;
	Check(MatchProjection(p.r, p.e, proj, &camera), "same scene camera and jitter");
	proj[8] *= -1;
	Check(!MatchProjection(p.r, p.e, proj, &camera), "jitter sign mismatch");
	proj[8] *= -1;
	const auto base = [&] { return Assess(true, p.r, &p.e, false, false, true, true); };
	// (2026-12-20: the spatial write stores through the output's descriptor: any uncompressed colour output takes it on
	// the base path; before, a refused output stayed unwritten, a black scene)
	Check(base().LinearReady(), "the RGBA16F render-target output takes the spatial write");
	static const U::Session session {0, U::Find("PPSA38500", "01.002.001"), 1920, 1080, 12800 * U::kMiB, nullptr};
	U::g_active.store(&session);
	Check(base().TemporalReady() && UpscalerContract(p.r, p.e, base()), "the title's mfsr2 views with a session");
	// KYTY_PSSR_LIVE: the live height is clamped to the path's range and becomes the load's scale.
	Check(U::WantedRenderHeight() == 1080, "the start's height until a live request");
	Check(U::SetLiveHeight(500) == 720 && U::WantedRenderHeight() == 720 && U::g_scale == U::ScaleFor(*session.title, 720),
	      "a live request below 720p is clamped, the scale follows");
	Check(U::SetLiveHeight(1441) == 1440 && U::SetLiveHeight(1297) == 1296, "above 1440p clamped; odd heights made even");
	U::g_live_h.store(0);
	U::g_scale = 0.5f;
	Check(!AssessGpu(p).LinearReady(), "and still refused by the Pro-mode contract");
	Packet q = p; // 720p (the lower end of the session's range)
	q.r.width  = 1280;
	q.r.height = 720;
	SetTexture(q.r.input, 1280, 720, kRgba16f, 0x200000000ull, 27);
	SetTexture(q.r.depth, 1280, 720, kR32f, 0x300000000ull, 24);
	SetTexture(q.r.motion, 1280, 720, kRg16f, 0x400000000ull, 27);
	q.r.depth[6] = q.r.motion[6] = 1u << 21u;
	q.r.depth[3]  = (q.r.depth[3] & ~4095u) | 516;
	q.r.motion[3] = (q.r.motion[3] & ~4095u) | 556;
	Check(Assess(true, q.r, &q.e, false, false, true, true).LinearReady(), "a 720p render on the base path");
	p.r.output[6] |= 1u << 21u;
	Check(!base().LinearReady(), "compressed output");
	p.r.output[6]   = 0;
	// (the title's mfsr2 views, BaseConsoleViews: what the route's HLX input takes; the spatial write needs none of them since
	// 2026-12-20, it stores through the output's own descriptor)
	p.e.dispatch_id = 0;
	Check(!BaseConsoleViews(p.r, p.e, Session()) && base().LinearReady(), "no dispatch serial: not the title's views, the spatial write still");
	p.e.dispatch_id = 3;
	p.r.exposure[0] = p.r.motion[0];
	Check(!BaseConsoleViews(p.r, p.e, Session()), "exposure aliases motion");
	U::g_active.store(nullptr);
	// The reversible exposure curve (David's e7bc2feec/c4afec49e; KYTY_PSSR_TONEMAP_BRIDGE uses it, TestPerceptualBridge)
	for (float c: {0.0f, 0.01f, 0.5f, 1.0f, 8.0f, 100.0f}) {
		const float y = Compress(c, 2.0f);
		Check(y >= 0.0f && y < 1.0f && std::abs(Expand(y, 2.0f) - c) <= 0.02f * c + 1e-4f, "exposure curve inverts");
	}
}

// pssr_pack.s's mode bits.
void TestPackSwitches() {
	Check(PackMode(false, false) == 0, "neither: the plain copy4");
	Check(PackMode(true, false) == kPackCbSil && kPackCbSil == 1, "silhouette repair is pssr_pack.s bit 0");
	Check(PackMode(false, true) == kPackTonemap && kPackTonemap == 2, "exposure compression is bit 1");
	Check(PackMode(true, true) == 3, "both");
}

// KYTY_PSSR_TONEMAP_BRIDGE: the flags, the curve and its inverse (David's c4afec49e TestPerceptualBridge), the exposure
// image it takes and the history reset.
void TestPerceptualBridge() {
	const Packet p = Ppsa38500At1080();
	namespace T    = Picture::Upscale;
	Check(UpscalerFlags(p.r, false) == (T::kDynamic | T::kHdr | T::kInverted), "default HDR flags unchanged");
	Packet a = p;
	a.r.flags |= Pssr::kAutoExposure;
	Check(UpscalerFlags(a.r, true) == (T::kDynamic | T::kInverted), "perceptual bridge clears HDR and AutoExposure");
	Check(UpscalerFlags(p.r, true) == 0x48, "the bridge's helper flags: SDR, inverted, dynamic");
	Check(!ValidExposure(0.0f) && !ValidExposure(-2.0f) && !ValidExposure(NAN) && !ValidExposure(1e7f), "no usable exposure");
	Check(ValidExposure(0.009145f) && ValidExposure(173.0f) && Compress(0.5f, NAN) == Compress(0.5f, 1.0f) && Expand(0.5f, 0.0f) == Expand(0.5f, 1.0f),
	      "noon's and evening's are; 1 stands in for an unusable one");
	// Round-trip accuracy across evening (exp=173), sunset (exp=3.2), and noon (exp=0.009145).
	const float cases[][2] = {{0.0009f, 173.0f}, {0.02f, 173.0f}, {0.1f, 3.2f}, {17.4f, 0.009145f}, {88.1f, 0.009145f}};
	for (const auto& kv: cases) {
		const float y = Compress(kv[0], kv[1]);
		const float r = Expand(y, kv[1]);
		Check(y >= 0.0f && y < 1.0f, "forward output strictly in [0, 1)");
		Check(std::fabs(r - kv[0]) / std::max(kv[0], 1e-5f) < 1e-3f, "perceptual round-trip within 0.1%");
	}
	Check(Compress(-5.0f, 1.0f) == 0.0f && Compress(NAN, 1.0f) == 0.0f, "forward clamps negative and NaN to 0");
	Check(Expand(-1.0f, 1.0f) == 0.0f && Expand(NAN, 1.0f) == 0.0f, "inverse clamps negative and NaN to 0");
	const float hi = Expand(1.5f, 0.001f);
	Check(std::isfinite(hi) && hi <= 65504.0f && hi > 0.0f, "inverse clamps overshoot safely within finite FP16");
	Check(Compress(1e9f, 1.0f) <= std::sqrt(0.999f) && Expand(Compress(1e9f, 1.0f), 1.0f) <= 65504.0f,
	      "the brightest colour stays below 1 and comes back finite");

	// The exposure image: the base console's 1x1 RGBA32F (BaseConsoleViews), R32F and RG32F; nothing else.
	Packet q = Ppsa38500At1080();
	Check(!HasExposureImage(q.r), "no exposure image (the Pro-mode reference packet): no bridge");
	SetTexture(q.r.exposure, 1, 1, 77, 0x500000000ull);
	Check(HasExposureImage(q.r), "1x1 RGBA32F");
	SetTexture(q.r.exposure, 1, 1, kR32f, 0x500000000ull);
	Check(HasExposureImage(q.r), "1x1 R32F");
	SetTexture(q.r.exposure, 1, 1, 64, 0x500000000ull);
	Check(HasExposureImage(q.r), "1x1 RG32F");
	SetTexture(q.r.exposure, 1, 1, kRgba16f, 0x500000000ull);
	Check(!HasExposureImage(q.r), "a 16-bit format is not the exposure the curve was made for");
	SetTexture(q.r.exposure, 2, 1, 77, 0x500000000ull);
	Check(!HasExposureImage(q.r), "not 1x1");
	SetTexture(q.r.exposure, 1, 1, 77, 0x500000000ull);
	q.r.exposure[6] |= 1u << 21u;
	Check(!HasExposureImage(q.r), "compressed");
	SetTexture(q.r.exposure, 1, 1, 77, 0x500000000ull);
	q.r.exposure[3] = (q.r.exposure[3] & ~4095u) | 0xfadu; // X reads Y
	Check(!HasExposureImage(q.r), "X not in place");
	SetTexture(q.r.exposure, 1, 1, 77, 0x100000000ull);
	Check(!HasExposureImage(q.r), "aliases the output the unpack writes");

	// The history reset: more than 6x either way between two valid exposures.
	Check(!ExposureJump(1.0f, 1.0f) && !ExposureJump(1.0f, 5.9f) && !ExposureJump(5.9f, 1.0f), "small changes keep the history");
	Check(ExposureJump(0.009145f, 173.0f) && ExposureJump(173.0f, 0.009145f) && ExposureJump(1.0f, 6.5f), "noon <-> evening resets");
	Check(!ExposureJump(0.0f, 173.0f) && !ExposureJump(173.0f, NAN) && !ExposureJump(1e7f, 1.0f), "invalid values never reset");
}

// Ghost of Yotei 02.002.000 and Marvel's Wolverine 01.001.005 (title-profiles/*.pssr.json): the packets as those games send them on the base
// console, from runs on 2026-12-22. Both change their render size inside images that stay as they are.
void TestYoteiAndWolverine() {
	BaseSession session {.on = true, .auto_exposure = true, .own_render_size = true, .output = {3840, 2160}, .render_size_ok = [](uint32_t, uint32_t) { return true; }};
	const auto  takes = [&session](const Packet& p) {
		const Verdict v = Picture::Adapters::Pssr::Assess(&p.r, &p.e, {}, {.render = {3840, 2160}}, session); // (packetRoute.cpp's limit for such a game)
		return UpscalerContract(p.r, p.e, v);
	};
	const auto sized = [](Packet p, uint32_t w, uint32_t h) {
		p.r.width = w, p.r.height = h;
		return p;
	};
	Packet wolverine = Ppsa38500At1080();
	SetTexture(wolverine.r.output, 3840, 2160, kR11g11b10f, 0x100000000ull, 27);
	SetTexture(wolverine.r.input, 2560, 1440, kR11g11b10f, 0x200000000ull, 27);
	SetTexture(wolverine.r.exposure, 1, 1, 77, 0x500000000ull, 5);
	wolverine.r.motion_scale[0] = wolverine.r.motion_scale[1] = -1;
	wolverine.r.pre_exposure                                  = 0.25f;
	wolverine.e.color_space                                   = 1;
	wolverine.e.present                                       = Pssr::kHasColorSpace | Pssr::kHasDepthRange;
	wolverine.e.depth_range[0]                                = 0.1f;
	wolverine.e.depth_range[1]                                = 10000;
	Check(takes(sized(wolverine, 2560, 1440)) && takes(sized(wolverine, 1920, 1080)), "Marvel's Wolverine's packet, at the sizes it changes between");
	Check(!takes(sized(wolverine, 2944, 1656)), "but not a render size its images do not hold");

	Packet yotei = Ppsa38500At1080();
	SetTexture(yotei.r.output, 3840, 2160, kRgba16f, 0x100000000ull, 27);
	yotei.r.output[6] |= (1u << 21u) | (1u << 20u); // META_COMPRESS and WRITE_COMPRESS
	SetTexture(yotei.r.input, 2944, 1656, kRgba16f, 0x200000000ull, 27);
	SetTexture(yotei.r.depth, 2944, 1656, kR32f, 0x300000000ull, 27);
	SetTexture(yotei.r.motion, 2944, 1656, kRg16f, 0x400000000ull, 27);
	yotei.r.motion_scale[0] = -2560;
	yotei.r.motion_scale[1] = -1440;
	yotei.r.pre_exposure    = 0.5f;
	yotei.e.present         = Pssr::kHasColorSpace | Pssr::kHasDepthRange;
	yotei.e.depth_range[0]  = 10;
	yotei.e.depth_range[1]  = 1e7f;
	yotei                   = sized(yotei, 2560, 1440);
	Check(Tex(yotei.r.output).MetaCompress() && Tex(yotei.r.output).WriteCompress(), "Ghost of Yotei's output has DCC, kept right for a shader's writes");
	Check(takes(yotei) && takes(sized(yotei, 2944, 1656)) && takes(sized(yotei, 1920, 1080)), "Ghost of Yotei's packet");
	session.own_render_size = false;
	Check(!takes(yotei), "a compressed output is refused on any other route");
	session.own_render_size = true;
	yotei.r.output[6] &= ~(1u << 20u);
	Check(!takes(yotei), "and so is one whose DCC a shader's write would leave wrong");

	// Neither has an exposure an upscaler can be told of: it meters by itself. GTA VI's stays as the packet says.
	Check((UpscalerFlags(wolverine.r, false, true) & Picture::Upscale::kAutoExposure) != 0, "auto exposure");
	Check((UpscalerFlags(wolverine.r, false) & Picture::Upscale::kAutoExposure) == 0, "only where the route's file says so");
	Check((UpscalerFlags(wolverine.r, true, true) & Picture::Upscale::kAutoExposure) == 0, "display colours have it in them");

	// Marvel's Wolverine writes a smaller output while it loads.
	Check(Pssr::OutputSize(3840, 2160, 2560, 1440) == std::pair<uint32_t, uint32_t> {2560, 1440}, "a smaller output of the same shape");
	Check(Pssr::OutputSize(3840, 2160, 2560, 1600) == std::pair<uint32_t, uint32_t> {3840, 2160}, "another shape keeps the context's size");
	Check(Pssr::OutputSize(3840, 2160, 3840, 2160) == std::pair<uint32_t, uint32_t> {3840, 2160}, "the context's own size");

	const std::filesystem::path folder = KYTY_TITLE_PROFILES;
	for (const char* name: {"PPSA26344-02.002.000.pssr.json", "PPSA03671-01.001.005.pssr.json"}) {
		const auto entry = Loader::PssrUnlock::ReadEntry(folder / name);
		Check(entry.title != nullptr && entry.title->auto_exposure && entry.title->title_render_size, name);
	}
	namespace U = Loader::PssrUnlock;
	const U::Session loading {0, U::Find("PPSA03671", "01.001.005"), 0, 0, 12000 * U::kMiB, nullptr};
	U::g_active.store(&loading);
	Check(U::AcceptsOutput(2560, 1440) && U::AcceptsOutput(3840, 2160), "Wolverine requests 1440p during startup");
	Check(!U::AcceptsOutput(2560, 1600) && !U::AcceptsOutput(7680, 4320) && !U::AcceptsOutput(640, 360),
	      "dynamic contexts respect the output aspect and size limits");
	U::g_active.store(nullptr);
	// 123 overran the game's own table of 67 entries at the start.
	const auto no_blocks = Loader::PssrUnlock::ReadEntry(folder / "PPSA26344-02.002.000.pssr.json");
	Check(no_blocks.title != nullptr && no_blocks.title->shared_blocks == 0 && no_blocks.title->context_blocks == 0,
	      "Ghost of Yotei is asked for no library memory");
	const auto gta = Loader::PssrUnlock::ReadEntry(folder / "PPSA38500-01.003.001.pssr.json");
	Check(gta.title != nullptr && !gta.title->auto_exposure && !gta.title->title_render_size, "GTA VI's route is as it was");
}

} // namespace

int main() {
	setenv("KYTY_TITLE_PROFILES_DIR", KYTY_TITLE_PROFILES, 1);
	TestReference();
	TestLinearRefusals();
	TestTemporalReport();
	TestUpscalerContract();
	TestYoteiAndWolverine();
	TestModeAndLogGate();
	TestPssrFiles();
	TestPssrUnlock();
	TestPssrUnlockSaros();
	TestBaseViews();
	TestPackSwitches();
	TestPerceptualBridge();
	std::printf("NativeGpuPssrBridgeTests: %d checks passed\n", g_checks);
	return 0;
}
