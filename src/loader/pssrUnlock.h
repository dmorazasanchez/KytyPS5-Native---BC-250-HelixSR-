#pragma once

// PSSR on the base console (KYTY_PSSR_BASE=1; off by default). For an executable that has a file (pssrUnlockFile.h), the compares that
// send its renderer down the PS5 Pro's PSSR (mfsr2) path are changed, before guest entry, to take that path on the base
// console. The title's cached SoC value, its guard and every other read of it stay as shipped, so the title keeps its
// base-console graphics settings and Kyty stays in base mode (no Pro mode, no extra 1216 MiB). The PSSR packets then
// reach the native upscaler (KYTY_NATIVE_PSSR, hlx-hdr unless set otherwise), which hands the title's own PSSR inputs to
// HLX.
//
// The executables are data; one installer (pssrUnlockInstall.h) checks and applies any of them, and refuses
// with a logged reason instead of stopping the launch. The PPSA38500 entry and the method are David's (dmorazasanchez):
// beta d1deec7bd, 1c53e545a, e3c55e44e (his PSSR unlock headers): the 22 compare sites, the scale load that resumes
// the title's own multiply, the renderer and memory checks. Changed here: the render size comes from the player's
// render choice (preset or Render resolution, 720p..1440p) instead of a fixed 1080p; the memory check uses the title's
// direct-memory size instead of requiring exactly 12800 MiB; the sites are checked by their bytes against the file
// instead of a SHA-256 of the whole file (the convention of the other render patches here).
//
// Two kinds of entry (2026-12-20, Saros PPSA07631 01.005.002 added; the PPSA38500 01.002.001 entry is unchanged;
// 2026-12-22: PPSA38500 01.003.001 added as an entry of its own):
// - compare sites + a render-scale load + renderer state (PPSA38500, David's): the title's renderer picks the PSSR path
//   by its cached SoC byte, and Kyty sets the render size through the replaced scale load;
// - byte patches + the title's own render size (PPSA07631): Unreal Engine's PSSR plugin (SIE_MFSR) starts only when the
//   engine's cached sceKernelIsTrinityMode() answer is true; one patch makes the plugin's startup take it as true while
//   every other reader (device profile, dynamic-resolution mode) keeps the base console's answer. The render size is the
//   engine's own dynamic resolution, changing from frame to frame (its bounds are the Render resolution rows' backend,
//   loader/renderDrsBounds.h): the route lays its upscaler out for the largest size the bounds allow (MaxRender) and
//   passes each frame's size, as the TAA route does for dynamic resolution. The engine allocates the library's blocks one at a time (blocks_apart), so they are checked one by
//   one instead of as one range.
//
// Header-only and pure apart from the session pointer; the parts without guest memory are unit-tested in
// tests/NativeGpuPssrBridgeTests.cpp (TestPssrUnlock, TestPssrUnlockSaros, TestBaseViews).

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace Loader::PssrUnlock {

constexpr uint64_t kMiB   = 1ull << 20u;
constexpr uint64_t kBlock = 2 * kMiB; // the PSSR library's memory block

struct Title {
	std::string           title_id, app_ver;
	uint64_t              text_filesz = 0; // the executable's first PT_LOAD (code), as shipped
	uint64_t              min_mapped  = 0; // the mapped image covers every RVA below
	uint32_t              soc         = 0; // the title's cached SoC byte (1: Pro)
	std::vector<uint32_t> sites;           // "cmp byte [soc], 1" that select the PSSR path: the immediate becomes 0
	struct Span {
		uint32_t rva = 0, bytes = 0;
	};
	std::vector<Span> intact;           // compared with the file before any write: another patch there is a conflict
	uint32_t          scale_site   = 0; // the PSSR path's render-scale load (replaced, ScaleLoad)
	uint32_t          scale_resume = 0; // where the title's own multiply, truncate and stores continue
	// The PSSR library's memory as the title allocates it: blocks of kBlock, one allocation each.
	uint32_t shared_blocks = 0, context_blocks = 0;
	// The packets carry an exposure whose meaning is not known (or none), with a pre-exposure: the upscaler meters by itself.
	bool auto_exposure = false;
	uint32_t output_w = 0, output_h = 0; // the PSSR context's output (the title's 4K)
	// Renderer state read at each PSSR stage (RVAs of 32-bit values)
	uint32_t support = 0, mode = 0, render_w = 0, render_h = 0, post_w = 0, post_h = 0, display_w = 0, display_h = 0, pool = 0;
	uint32_t support_bit = 0, mode_value = 0, pool_pages = 0;
	// The render sizes offered on this path (heights; the width follows the output's aspect)
	uint32_t min_render_h = 0, max_render_h = 0, default_render_h = 0;
	// Byte patches (the second kind of entry): each `from` is checked against the loaded code and the file, then
	// replaced by `to` (same length, at most 8 bytes).
	struct Patch {
		uint32_t rva = 0;
		uint8_t  len = 0;
		uint8_t  from[8] {}, to[8] {};
	};
	std::vector<Patch> patches;
	// The title's own dynamic resolution sets the render size, frame by frame (no scale load, no renderer state read; the
	// inputs may be larger images than the frame's size).
	bool title_render_size = false;
	// The library's blocks come one allocation each, anywhere in the title's direct memory (not one contiguous range):
	// checked block by block (Apart), and the kernel's record is queried per block.
	bool blocks_apart = false;
};

// "cmp byte [rip + disp32], 1" whose operand is the SoC byte.
inline bool SiteMatches(const uint8_t* p, uint32_t rva, uint32_t soc) {
	int32_t disp = 0;
	std::memcpy(&disp, p + 2, sizeof(disp));
	return p[0] == 0x80 && p[1] == 0x3d && p[6] == 1 && static_cast<int64_t>(rva) + 7 + disp == soc;
}

// A byte patch's `from` at p (the loaded code, or the file's bytes).
inline bool PatchMatches(const uint8_t* p, const Title::Patch& patch) {
	return patch.len > 0 && patch.len <= 8 && std::memcmp(p, patch.from, patch.len) == 0;
}

// movabs rax, &scale; vmovss xmm0, [rax]; jmp rel8 resume. 16 bytes; false when resume is out of rel8 reach.
inline bool ScaleLoad(uint64_t scale_address, uint32_t site, uint32_t resume, std::array<uint8_t, 16>* code) {
	const int64_t rel = static_cast<int64_t>(resume) - (static_cast<int64_t>(site) + 16);
	if (rel < -128 || rel > 127) return false;
	*code = {0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xc5, 0xfa, 0x10, 0x00, 0xeb, static_cast<uint8_t>(rel)};
	std::memcpy(code->data() + 2, &scale_address, sizeof(scale_address));
	return true;
}

// The render height for the player's choice: a Render resolution height or percent (of the 1440p a base PS5 renders,
// the same meaning as on the TAA route), else the HLX preset's ratio, else the title's default; kept within the path's
// range. preset: KYTY_UPSCALE_PRESET's value or nullptr; rr_fixed / rr_percent: 0 when not chosen.
inline uint32_t RenderHeight(const Title& t, const char* preset, uint32_t rr_fixed, uint32_t rr_percent) {
	double h = t.default_render_h;
	if (rr_fixed != 0) {
		h = rr_fixed;
	} else if (rr_percent != 0) {
		h = 1440.0 * rr_percent / 100.0;
	} else if (preset != nullptr) {
		static constexpr struct {
			const char* name;
			double      ratio;
		} kPresets[] = {{"dlaa", 1.0},     {"ultra_quality", 1.3}, {"quality", 1.5},
		                {"balanced", 1.7}, {"performance", 2.0},   {"ultra_performance", 3.0}};
		for (const auto& p: kPresets) {
			if (std::strcmp(preset, p.name) == 0) h = t.output_h / p.ratio;
		}
	}
	auto v = static_cast<uint32_t>(h + 0.5);
	if (v < t.min_render_h) v = t.min_render_h;
	if (v > t.max_render_h) v = t.max_render_h;
	return v & ~1u;
}
// The scale the title multiplies its output by (exact for the heights above: h / output_h).
inline float ScaleFor(const Title& t, uint32_t height) {
	return static_cast<float>(height) / static_cast<float>(t.output_h);
}
// Within the path's heights, at the output's aspect (the title truncates output * scale: one pixel of slack).
inline bool RenderSizeOk(const Title& t, uint32_t w, uint32_t h) {
	const int64_t skew = static_cast<int64_t>(w) * t.output_h - static_cast<int64_t>(h) * t.output_w;
	return h >= t.min_render_h && h <= t.max_render_h && skew <= static_cast<int64_t>(t.output_h) &&
	       -skew <= static_cast<int64_t>(t.output_h);
}

struct Renderer {
	uint32_t soc, support, mode, render_w, render_h, post_w, post_h, display_w, display_h, pages;
};
inline bool Ready(const Title& t, const Renderer& s, uint32_t want_h) {
	if (t.title_render_size) return true; // (no renderer state is read; each dispatch's size is checked by the bridge)
	return s.soc == 0 && (s.support & t.support_bit) != 0 && s.mode == t.mode_value &&
	       RenderSizeOk(t, s.render_w, s.render_h) && s.render_h + 1 >= want_h && s.render_h <= want_h + 1 &&
	       s.post_w == t.output_w &&
	       s.post_h == t.output_h && s.display_w == s.post_w && s.display_h == s.post_h && s.pages == t.pool_pages;
}

// The library's blocks: `expected` contiguous kBlock blocks inside the title's direct memory.
template <class Block>
bool Contiguous(const Block* blocks, uint64_t count, uint64_t expected, uint64_t direct_total) {
	if (blocks == nullptr || expected == 0 || count != expected || direct_total < count * kBlock ||
	    blocks[0].offset % kBlock != 0 || blocks[0].offset > direct_total - count * kBlock) {
		return false;
	}
	for (uint64_t i = 0; i < count; ++i) {
		if (blocks[i].offset != blocks[0].offset + i * kBlock || blocks[i].size != kBlock) return false;
	}
	return true;
}

// The library's blocks one by one (blocks_apart): `expected` blocks of kBlock, each aligned and inside the title's direct
// memory, none twice and none in `avoid` (the shared blocks, when checking a context's). O(n^2): n <= 123.
template <class Block>
bool Apart(const Block* blocks, uint64_t count, uint64_t expected, uint64_t direct_total, const uint64_t* avoid = nullptr,
           uint64_t avoid_count = 0) {
	if (blocks == nullptr || expected == 0 || count != expected) return false;
	for (uint64_t i = 0; i < count; ++i) {
		const uint64_t o = blocks[i].offset;
		if (blocks[i].size != kBlock || o % kBlock != 0 || direct_total < kBlock || o > direct_total - kBlock) return false;
		for (uint64_t j = 0; j < i; ++j) if (blocks[j].offset == o) return false;
		for (uint64_t j = 0; j < avoid_count; ++j) if (avoid[j] == o) return false;
	}
	return true;
}

enum class Stage { Initialize, Shared, Context, Dispatch, ReleaseContext, ReleaseShared };
struct Session {
	uintptr_t    base;
	const Title* title;
	uint32_t     render_w, render_h; // what the scale asks for
	uint64_t     direct_total;
	bool (*check)(Stage, uint64_t, uint64_t);
	// blocks_apart entries: the kernel's record of each block, and (KYTY_PSSR_BASE_FREE) its host pages back
	bool (*take_blocks)(Stage, const uint64_t* offsets, uint64_t count) = nullptr;
	// title_render_size entries: the largest render size the title's dynamic resolution allows now
	void (*max_render)(uint32_t* w, uint32_t* h) = nullptr;
};
inline std::atomic<const Session*> g_active {};
// The scale the replaced load reads (data, never code).
alignas(4) inline float g_scale = 0.5f;

// KYTY_PSSR_LIVE (on by default): the render height asked for during play (0: the one at start, Session::render_h). Written by the
// live render scale's thread before it asks the title for its reset, read by the stage checks.
inline std::atomic<uint32_t> g_live_h {0};

inline const Session* Active() {
	return g_active.load(std::memory_order_acquire);
}
inline bool Enabled() {
	return Active() != nullptr;
}
// Asked for (KYTY_PSSR_BASE=1), and Install has not answered yet: it needs the game's code in place, and the menu looks before that. For one who
// also asks Enabled: this first, for a session is there before the answer.
inline std::atomic<bool> g_answered {false};
inline bool              Deciding() {
	static const bool asked = [] {
		const char* v = std::getenv("KYTY_PSSR_BASE");
		return v != nullptr && std::strcmp(v, "1") == 0;
	}();
	return !g_answered.load(std::memory_order_acquire) && asked;
}
inline bool Check(Stage stage, uint64_t addr = 0, uint64_t bytes = 0) {
	const auto* s = Active();
	return s != nullptr && s->check(stage, addr, bytes);
}
inline bool BlocksApart() {
	const auto* s = Active();
	return s != nullptr && s->title->blocks_apart;
}
inline bool AutoExposure() {
	const auto* s = Active();
	return s != nullptr && s->title->auto_exposure;
}
inline bool TakeBlocks(Stage stage, const uint64_t* offsets, uint64_t count) {
	const auto* s = Active();
	return s != nullptr && s->take_blocks != nullptr && s->take_blocks(stage, offsets, count);
}
// The title's own dynamic resolution sets the render size frame by frame (PPSA07631): the inputs may be larger images
// than the frame's size, and the route lays its upscaler out for MaxRender.
inline bool DynamicInputs() {
	const auto* s = Active();
	return s != nullptr && s->title->title_render_size;
}
// The largest render size now (DynamicInputs), within the output; {0, 0} without a session or a source.
inline void MaxRender(uint32_t* w, uint32_t* h) {
	*w = *h = 0;
	const auto* s = Active();
	if (s == nullptr || s->max_render == nullptr) return;
	s->max_render(w, h);
	*w = std::min(*w, s->title->output_w);
	*h = std::min(*h, s->title->output_h);
}
// The path sets the render size through the replaced scale load (PPSA38500), not the title's own resolution.
inline bool OwnsScale() {
	const auto* s = Active();
	return s != nullptr && !s->title->title_render_size;
}
inline uint32_t SharedBlocks() {
	const auto* s = Active();
	return s != nullptr ? s->title->shared_blocks : 0;
}
inline uint32_t ContextBlocks() {
	const auto* s = Active();
	return s != nullptr ? s->title->context_blocks : 0;
}
inline uint64_t DirectTotal() {
	const auto* s = Active();
	return s != nullptr ? s->direct_total : 0;
}
// PPSA03671 requests 1440p shared resources and a context before switching to 4K.
// Keep the same minimum and aspect ratio as Pssr::OutputSize for dynamic titles.
inline bool AcceptsOutput(uint32_t w, uint32_t h) {
	const auto* s = Active();
	if (s == nullptr) return false;
	const auto& t = *s->title;
	if (w == t.output_w && h == t.output_h) return true;
	return t.title_render_size && w >= 960 && h >= 540 && w < t.output_w && h < t.output_h &&
	       uint64_t {w} * t.output_h == uint64_t {h} * t.output_w;
}
inline uint32_t WantedRenderHeight() {
	const auto*    s = Active();
	const uint32_t h = g_live_h.load(std::memory_order_acquire);
	return h != 0 ? h : s != nullptr ? s->render_h : 0;
}
// The render height h (clamped to the path's range, even) becomes the scale the replaced load reads; the title applies
// it at its next render-size reset. Returns the height set, 0 without a session.
inline uint32_t SetLiveHeight(uint32_t h) {
	const auto* s = Active();
	if (s == nullptr || s->title->title_render_size) return 0;
	if (h < s->title->min_render_h) h = s->title->min_render_h;
	if (h > s->title->max_render_h) h = s->title->max_render_h;
	h &= ~1u;
	g_live_h.store(h, std::memory_order_release);
	__atomic_store_n(reinterpret_cast<uint32_t*>(&g_scale), std::bit_cast<uint32_t>(ScaleFor(*s->title, h)), __ATOMIC_RELEASE);
	return h;
}
inline bool SessionRenderSizeOk(uint32_t w, uint32_t h) {
	const auto* s = Active();
	return s != nullptr && RenderSizeOk(*s->title, w, h);
}

} // namespace Loader::PssrUnlock
