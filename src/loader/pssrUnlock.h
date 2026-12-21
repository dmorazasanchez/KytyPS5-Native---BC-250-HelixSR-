#pragma once

// PSSR on the base console (KYTY_PSSR_BASE=1; off by default). For an executable listed in kTitles, the compares that
// send its renderer down the PS5 Pro's PSSR (mfsr2) path are changed, before guest entry, to take that path on the base
// console. The title's cached SoC value, its guard and every other read of it stay as shipped, so the title keeps its
// base-console graphics settings and Kyty stays in base mode (no Pro mode, no extra 1216 MiB). The PSSR packets then
// reach the native upscaler (KYTY_NATIVE_PSSR, hlx-hdr unless set otherwise), which hands the title's own PSSR inputs to
// HLX.
//
// The executables are data (kTitles); one installer (pssrUnlockInstall.h) checks and applies any of them, and refuses
// with a logged reason instead of stopping the launch. The PPSA38500 entry and the method are David's (dmorazasanchez):
// beta d1deec7bd, 1c53e545a, e3c55e44e (his PSSR unlock headers): the 22 compare sites, the scale load that resumes
// the title's own multiply, the renderer and memory checks. Changed here: the render size comes from the player's
// render choice (preset or Render resolution, 720p..1440p) instead of a fixed 1080p; the memory check uses the title's
// direct-memory size instead of requiring exactly 12800 MiB; the sites are checked by their bytes against the file
// instead of a SHA-256 of the whole file (the convention of the other render patches here).
//
// Two kinds of entry (2026-12-20, Saros PPSA07631 01.005.002 added; the PPSA38500 entry is unchanged):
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
#include <cstring>

namespace Loader::PssrUnlock {

constexpr uint64_t kMiB   = 1ull << 20u;
constexpr uint64_t kBlock = 2 * kMiB; // the PSSR library's memory block

struct Title {
	const char*     title_id;
	const char*     app_ver;
	uint64_t        text_filesz; // the executable's first PT_LOAD (code), as shipped
	uint64_t        min_mapped;  // the mapped image covers every RVA below
	uint32_t        soc;         // the title's cached SoC byte (1: Pro)
	const uint32_t* sites;       // "cmp byte [soc], 1" that select the PSSR path: the immediate becomes 0
	size_t          site_count;
	const struct Span {
		uint32_t rva, bytes;
	}*     intact; // compared with the file before any write: another patch there is a conflict
	size_t intact_count;
	uint32_t        scale_site;   // the PSSR path's render-scale load (replaced, ScaleLoad)
	uint32_t        scale_resume; // where the title's own multiply, truncate and stores continue
	// The PSSR library's memory as the title allocates it: blocks of kBlock, one allocation each.
	uint32_t shared_blocks, context_blocks;
	uint32_t output_w, output_h; // the PSSR context's output (the title's 4K)
	// Renderer state read at each PSSR stage (RVAs of 32-bit values)
	uint32_t support, mode, render_w, render_h, post_w, post_h, display_w, display_h, pool;
	uint32_t support_bit, mode_value, pool_pages;
	// The render sizes offered on this path (heights; the width follows the output's aspect)
	uint32_t min_render_h, max_render_h, default_render_h;
	// Byte patches (the second kind of entry): each `from` is checked against the loaded code and the file, then
	// replaced by `to` (same length, at most 8 bytes).
	const struct Patch {
		uint32_t rva;
		uint8_t  len;
		uint8_t  from[8], to[8];
	}*     patches     = nullptr;
	size_t patch_count = 0;
	// The title's own dynamic resolution sets the render size, frame by frame (no scale load, no renderer state read; the
	// inputs may be larger images than the frame's size).
	bool title_render_size = false;
	// The library's blocks come one allocation each, anywhere in the title's direct memory (not one contiguous range):
	// checked block by block (Apart), and the kernel's record is queried per block.
	bool blocks_apart = false;
};

// PPSA38500 01.002.001 (David's measurements, beta PSSR unlock header at 856cb568a).
constexpr uint32_t kPpsa38500Sites[] = {
    0x62e5ef3, 0x62e5f8b, 0x62e6768, 0x62e6c96, // support, init, release, dispatch
    0x2993530, 0x2afc165, 0x64b09ca, 0x64b103e, // mode getter, sizes, reset, startup
    0xf3445,   0xf3488,   0xf6e22,   0xf6e71,   0xf7012, 0xf7053, 0xfb9c7,
    0x356283,  0x14960f0, 0x14997a4, 0x3858248, 0x385829c, 0x38583da, 0x642b77a};
// The scale load and the code it resumes, the other mode-5 methods (18 bytes each, as David checks them), and a SoC
// compare that stays (0x3e0fb69: its 7 bytes only; the ultra_quality render preset's budget patch starts at 0x3e0fb75).
constexpr Title::Span kPpsa38500Intact[] = {{0x62e6bc5, 18}, {0x62e6c07, 18}, {0x62e6c18, 18}, {0x62e6c22, 18},
                                      {0x62e6a16, 18}, {0x8530d97, 18}, {0x64b13a0, 18}, {0x3e0fb69, 7}};
// PPSA07631 01.005.002 (eboot sha256 6d383b38..., the user's executable, analysed statically 2026-12-20: notes
// BC250/saros-pssr-route.md). The PS5 platform module's startup (0xc68a30) asks the engine's cached Pro answer
// (0xc69024: a function-static copy of sceKernelIsTrinityMode()) at 0xc68a53 and returns without PSSR when it is false;
// after it come sceSysmoduleLoadModule(0x137), libScePsml_mfsr2 Initialize / GetSharedRequirements /
// CreateSharedResources, the r.SIE.PSSR.PhysicalMemoryBlockPoolSize pool (33 blocks in the game's config) and the flag
// 0x9425198 the view-family setup (0x69d0c00) needs, with r.SIE.PSSR.Enable (default 1; no config sets it), before it
// gives the view family the PSSR upscaler. The patch: that one call becomes `mov al, 1` (two bytes) and a 3-byte nop.
// The other nine callers of 0xc69024 (the `_Trinity` / `_Eco` device-profile name, the Turbo profile, the DRS mode,
// ...) keep the base console's answer. The intact spans: the call's function head and the flag store (another patch
// there is a conflict).
constexpr Title::Patch kPpsa07631Patches[] = {
    {0xc68a53, 5, {0xe8, 0xcc, 0x05, 0x00, 0x00}, {0xb0, 0x01, 0x0f, 0x1f, 0x00}}};
constexpr Title::Span kPpsa07631Intact[] = {{0xc68a30, 0x23}, {0xc68a58, 0x8}, {0xc68b30, 7}, {0xc69024, 0x10}};
constexpr Title    kTitles[]    = {
    {"PPSA38500", "01.002.001", 0x8f692dc, 0xe7c54e8, 0xe0e7650, kPpsa38500Sites, std::size(kPpsa38500Sites), kPpsa38500Intact,
     std::size(kPpsa38500Intact), 0x62e6bc5, 0x62e6c07, 123, 32, 3840, 2160, 0xb3d212c, 0xb3d2130, 0xd6fabb0, 0xd6fabb4,
     0xd6ff360, 0xd6ff364, 0xc042d18, 0xcd74850, 0xe3d1f20, 0x10, 5, 0x2d80, 720, 1440, 1080},
    // Render heights: whatever the dynamic resolution's bounds allow (360p to 2160p, the rows' range); 1296p (the device
    // profile's 60 % of 2160, the largest size the engine preallocates on a base PS5) when the bounds are not read yet.
    // Shared 123 blocks as libScePsml_mfsr2 asks; a 4K context 32.
    {"PPSA07631", "01.005.002", 0x6f893ec, 0x9426000, 0, nullptr, 0, kPpsa07631Intact, std::size(kPpsa07631Intact), 0, 0,
     123, 32, 3840, 2160, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 360, 2160, 1296, kPpsa07631Patches,
     std::size(kPpsa07631Patches), true, true},
};

inline const Title* Find(const char* title_id, const char* app_ver) {
	for (const auto& t: kTitles) {
		if (std::strcmp(t.title_id, title_id) == 0 && std::strcmp(t.app_ver, app_ver) == 0) return &t;
	}
	return nullptr;
}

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
inline bool Check(Stage stage, uint64_t addr = 0, uint64_t bytes = 0) {
	const auto* s = Active();
	return s != nullptr && s->check(stage, addr, bytes);
}
inline bool BlocksApart() {
	const auto* s = Active();
	return s != nullptr && s->title->blocks_apart;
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
inline bool OutputIs(uint32_t w, uint32_t h) {
	const auto* s = Active();
	return s != nullptr && w == s->title->output_w && h == s->title->output_h;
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
