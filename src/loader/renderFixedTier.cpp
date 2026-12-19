#include "loader/renderFixedTier.h"

#include "graphics/native_gpu/imagePipeline.h"
#include "loader/renderGuestMemory.h"
#include "loader/renderResolution.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

// Astro Bot 01.019.000 (PPSA21564, eboot sha256 869427fe...), the user's executable, analysed statically (notes
// astro-render-control.md, 2026-12-11). RVAs from the executable's base:
// - Render tiers: 0 1920x1080, 1 and 2 2432x1368, 3 3328x1872, 4 3840x2160 (the game's debug-menu labels; tiers 0 and 1
//   post-process at 2432x1368). The DRS controller moves its tier within [min, max] (max 4 or 2 by game state; on the
//   box: 3328x1872 at the title screen, 2432x1368 in a level).
// - Per frame, 0xc62a77: `tier = G->fixed_flag ? G->fixed_tier : S->drs_tier`; a change rebuilds the targets.
//   G = *(u64*)(base + 0xF372CF8) (the settings object, on the heap): u8 +0x308ad5 fixed flag, i32 +0x3093b0 fixed tier,
//   i32 +0x3093b4 tier in use, u8 +0x3093c4 DRS reset (the game's own setter sets it with the flag). Defaults: flag 0,
//   tier 3. Retail code writes the flag only from dev settings and the debug menu.
// Kyty reads G and writes the flag and tier through loader/renderGuestMemory.h (the GEM backing's alias for the heap; a
// bad pointer is an error, not a crash), tier first, then the flag and the reset; re-applies them every 500 ms if the
// game changed them (logged, bounded); Game gives back the flag and tier as they were before Kyty's first write, with a
// reset.
// Heights between the tiers (RenderResolution::kTierPatchHeights): tier 3's size is rewritten at start in every copy the
// game reads it from (notes 2b; the 01.018 beta templates' method, David's commit c300ac2bc, plus the u16 copy and the
// ratio literal those missed): u32 widths and heights x3, f32 widths x3, u16 widths and heights, three inlined
// GetTierSize switches, and the width-ratio load redirected from the 3328.0 literal to the float table's tier-3 entry.
// 15 writes, all original bytes checked before any is written (a mismatch writes nothing). Then Fixed holds tier 3. Tier
// sizes are read when targets are built and by per-frame code, so the size is a start-time choice; the native tiers stay
// live. Game after a resize: the game's own DRS, with tier 3 at the resized size until the next start.
// Not covered: run on the box (n = 0 on 01.019; the method ran on 01.018 at 2944x1656).
namespace Loader::RenderFixedTier {
namespace {
namespace RR = RenderResolution;

constexpr uint64_t kSelect    = 0xc62a77; // mov rax,[rip+disp32] (G); cmp byte [rax+0x308ad5],0; ...
constexpr uint8_t  kSelectBytes[] = {0x48, 0x8b, 0x05, 0x7a, 0x02, 0x71, 0x0e, 0x80, 0xb8, 0xd5, 0x8a, 0x30, 0x00,
                                     0x00, 0x74, 0x10, 0x8b, 0x80, 0xb0, 0x93, 0x30, 0x00, 0x39, 0xc8, 0x0f, 0x84,
                                     0x6f, 0xfd, 0xff, 0xff, 0xeb, 0x0e, 0x8b, 0x83, 0xf0, 0x23, 0x00, 0x00};
constexpr uint64_t kSettings  = 0xF372CF8; // u64 G
constexpr uint64_t kFlag      = 0x308ad5;  // u8, in G
constexpr uint64_t kTier      = 0x3093b0;  // i32
constexpr uint64_t kTierInUse = 0x3093b4;  // i32
constexpr uint64_t kReset     = 0x3093c4;  // u8
constexpr char     kTitle[]   = "PPSA21564";
constexpr int      kLogMax    = 200;
constexpr auto     kTick      = std::chrono::milliseconds(500);

std::mutex              g_mutex;
std::condition_variable g_cv;
uint64_t                g_base   = 0;
int                     g_status = 0;
RR::Choice              g_choice;
bool                    g_wake  = false;
bool                    g_held  = false;
bool                    g_saved = false;
uint8_t                 g_saved_flag = 0; // the game's flag and tier before Kyty's first write
int32_t                 g_saved_tier = 3;
int                     g_logged     = 0;
Info                    g_last;

int                     g_patched_h  = 0; // tier 3 resized to this height at start (0: its own 1872)

bool ReadGuest(uint64_t va, void* dst, size_t n) {
	return RenderGuestMemory::Read(va, dst, n);
}
bool WriteGuest(uint64_t va, const void* src, size_t n) {
	return RenderGuestMemory::Write(va, src, n);
}

// ---- Tier 3's size at start (notes astro-render-control.md 2b; every RVA's original bytes verified on 01.019.000) ----
enum class Cell : uint8_t { U32Row, F32Row, U16Row, Switch, Ratio };
struct Site {
	uint64_t rva;
	Cell     cell;
	bool     height; // the heights row (U32Row / U16Row)
};
constexpr Site kSites[] = {
    {0x84849d4, Cell::U32Row, false}, {0x8714550, Cell::U32Row, false}, {0x87f1e80, Cell::U32Row, false},
    {0x84849c0, Cell::U32Row, true},  {0x8714564, Cell::U32Row, true},  {0x87f1e94, Cell::U32Row, true},
    {0x8714578, Cell::F32Row, false}, {0x87ede08, Cell::F32Row, false}, {0x87f1ea8, Cell::F32Row, false},
    {0x8714fe8, Cell::U16Row, false}, {0x8714ff2, Cell::U16Row, true},
    {0x739f2fa, Cell::Switch, false}, {0x740669a, Cell::Switch, false}, {0x7406736, Cell::Switch, false},
    {0x739df85, Cell::Ratio, false},
};
// Original bytes per cell kind: tiers 0..4 (1920, 2432, 2432, 3328, 3840 wide; 1080, 1368, 1368, 1872, 2160 high).
constexpr uint8_t kU32W[]  = {0x80, 0x07, 0, 0, 0x80, 0x09, 0, 0, 0x80, 0x09, 0, 0, 0x00, 0x0d, 0, 0, 0x00, 0x0f, 0, 0};
constexpr uint8_t kU32H[]  = {0x38, 0x04, 0, 0, 0x58, 0x05, 0, 0, 0x58, 0x05, 0, 0, 0x50, 0x07, 0, 0, 0x70, 0x08, 0, 0};
constexpr uint8_t kF32W[]  = {0, 0, 0xf0, 0x44, 0, 0, 0x18, 0x45, 0, 0, 0x18, 0x45, 0, 0, 0x50, 0x45, 0, 0, 0x70, 0x45};
constexpr uint8_t kU16W[]  = {0x80, 0x07, 0x80, 0x09, 0x80, 0x09, 0x00, 0x0d, 0x00, 0x0f};
constexpr uint8_t kU16H[]  = {0x38, 0x04, 0x58, 0x05, 0x58, 0x05, 0x50, 0x07, 0x70, 0x08};
// mov dword [rdi], 3328; mov dword [rsi], 1872 (GetTierSize's tier-3 case, inlined three times)
constexpr uint8_t kSwitch[] = {0xc7, 0x07, 0x00, 0x0d, 0x00, 0x00, 0xc7, 0x06, 0x50, 0x07, 0x00, 0x00};
// vmovss xmm3, [rip + 0xfad39b] (the 3328.0 literal at 0x834b328) -> [rip + 0x1453f27] (the f32 row 0x87f1ea8's tier-3
// entry, 0x87f1eb4): the previous/current width ratio stays 1 while the tier is steady.
constexpr uint8_t kRatioOff[] = {0xc5, 0xfa, 0x10, 0x1d, 0x9b, 0xd3, 0xfa, 0x00};
constexpr uint8_t kRatioOn[]  = {0xc5, 0xfa, 0x10, 0x1d, 0x27, 0x3f, 0x45, 0x01};

struct Bytes {
	uint8_t n = 0;
	uint8_t b[20] {};
};
// A site's original bytes, and the same with tier 3 at w x h.
void SiteBytes(const Site& s, int w, int h, Bytes* off, Bytes* on) {
	const auto put = [](Bytes* d, const uint8_t* src, size_t n) {
		d->n = static_cast<uint8_t>(n);
		std::memcpy(d->b, src, n);
	};
	const uint32_t v32 = static_cast<uint32_t>(s.height ? h : w);
	const uint16_t v16 = static_cast<uint16_t>(s.height ? h : w);
	const float    f   = static_cast<float>(w);
	switch (s.cell) {
		case Cell::U32Row:
			put(off, s.height ? kU32H : kU32W, 20), put(on, off->b, 20);
			std::memcpy(on->b + 12, &v32, 4);
			break;
		case Cell::F32Row:
			put(off, kF32W, 20), put(on, kF32W, 20);
			std::memcpy(on->b + 12, &f, 4);
			break;
		case Cell::U16Row:
			put(off, s.height ? kU16H : kU16W, 10), put(on, off->b, 10);
			std::memcpy(on->b + 6, &v16, 2);
			break;
		case Cell::Switch: {
			put(off, kSwitch, 12), put(on, kSwitch, 12);
			const auto w32 = static_cast<uint32_t>(w), h32 = static_cast<uint32_t>(h);
			std::memcpy(on->b + 2, &w32, 4);
			std::memcpy(on->b + 8, &h32, 4);
			break;
		}
		case Cell::Ratio: put(off, kRatioOff, 8), put(on, kRatioOn, 8); break;
	}
}

// Before the game runs (Setup): all sites checked, then all written; false (nothing written) on any mismatch.
bool ResizeTier3(uint64_t base, uint64_t size, int h) {
	const int w = h * 16 / 9;
	for (const auto& s: kSites) {
		Bytes off, on;
		SiteBytes(s, w, h, &off, &on);
		if (s.rva + off.n > size || std::memcmp(reinterpret_cast<const void*>(base + s.rva), off.b, off.n) != 0) {
			::printf("render fixed tier: tier 3's size at 0x%llx is not as analysed: not resized\n", static_cast<unsigned long long>(s.rva));
			std::fflush(stdout);
			char at[24];
			std::snprintf(at, sizeof(at), "0x%llx", static_cast<unsigned long long>(s.rva));
			ImagePipeline::ReportFallback("render", std::to_string(h) + "p", "the game's own size",
			                              std::string("this executable's tier 3 size is not as analysed (") + at + ")"); // (G47 B13)
			return false;
		}
	}
	for (const auto& s: kSites) {
		Bytes off, on;
		SiteBytes(s, w, h, &off, &on);
		std::memcpy(reinterpret_cast<void*>(base + s.rva), on.b, on.n); // (module bytes are writable here, like GamePatch's)
	}
	return true;
}

uint64_t Settings() {
	uint64_t g = 0;
	return ReadGuest(g_base + kSettings, &g, 8) ? g : 0;
}

void Log(const char* what, int tier, int in_use) {
	if (g_logged > kLogMax) return;
	if (g_logged++ == kLogMax) {
		::printf("render fixed tier: further re-apply lines not logged\n");
	} else {
		::printf("render fixed tier: %s: %s, tier %d = %dx%d (in use %d)\n", what, RR::Key(g_choice).c_str(), tier,
		         RR::TierWidth(tier, g_patched_h), RR::TierHeight(tier, g_patched_h), in_use);
	}
	std::fflush(stdout);
}

// Under g_mutex.
void Tick() {
	const uint64_t g = Settings();
	g_last.ready     = g != 0;
	if (g == 0) return;
	uint8_t flag = 0;
	int32_t tier = -1, in_use = -1;
	if (!ReadGuest(g + kFlag, &flag, 1) || !ReadGuest(g + kTier, &tier, 4) || !ReadGuest(g + kTierInUse, &in_use, 4)) return;
	g_last.tier          = in_use >= 0 && in_use < 5 ? in_use : -1;
	const uint8_t reset  = 1;
	const bool    want   = g_choice.kind == RR::Kind::Fixed;
	if (!want) {
		if (g_held) {
			WriteGuest(g + kTier, &g_saved_tier, 4);
			WriteGuest(g + kFlag, &g_saved_flag, 1);
			WriteGuest(g + kReset, &reset, 1);
			g_held = g_saved = false;
			::printf("render fixed tier: released (Game): flag %u, tier %d restored\n", g_saved_flag, g_saved_tier);
			std::fflush(stdout);
		}
		return;
	}
	const int32_t want_tier = RR::TierNow(g_choice.value, g_patched_h);
	if (want_tier < 0) return; // a height tier 3 was not resized to at this start: from the next start
	if (!g_saved) {
		g_saved_flag = flag;
		g_saved_tier = tier;
		g_saved      = true;
	}
	if (flag != 1 || tier != want_tier) {
		const bool    again = g_held;
		const uint8_t one   = 1;
		WriteGuest(g + kTier, &want_tier, 4);
		WriteGuest(g + kFlag, &one, 1);
		WriteGuest(g + kReset, &reset, 1);
		g_held = true;
		Log(again ? "re-applied" : "held", want_tier, in_use);
	}
}

void Worker() {
	std::unique_lock lock(g_mutex);
	for (;;) {
		const bool active = !g_last.ready || g_held || g_choice.kind == RR::Kind::Fixed;
		if (active) {
			g_cv.wait_for(lock, kTick, [] { return g_wake; });
		} else {
			g_cv.wait(lock, [] { return g_wake; });
		}
		g_wake = false;
		Tick();
	}
}

std::string TitleOfMenu() {
	const char* m = std::getenv("KYTY_MENU_SETTINGS"); // <config>/menu/<title id>, set by the run script
	if (m == nullptr) return "";
	const char* s = std::strrchr(m, '/');
	return s != nullptr ? s + 1 : m;
}
} // namespace

void Setup(uint64_t base, uint64_t size) {
	const char* off = std::getenv("KYTY_RENDER_FIXED_TIER");
	if (base == 0 || (off != nullptr && std::strcmp(off, "0") == 0)) return;
	const bool astro = TitleOfMenu() == kTitle;
	bool       ok    = kSelect + sizeof(kSelectBytes) <= size && kSettings + 8 <= size &&
	          std::memcmp(reinterpret_cast<const void*>(base + kSelect), kSelectBytes, sizeof(kSelectBytes)) == 0;
#if !defined(__linux__)
	ok = false;
#endif
	if (!ok) {
		if (astro) {
			std::scoped_lock lock(g_mutex);
			g_status = -1;
			::printf("render fixed tier: this executable is not Astro Bot 01.019.000 as analysed (tier selection differs): the "
			         "Render resolution rows are not available for this version\n");
			std::fflush(stdout);
		}
		return;
	}
	const char*      rr      = std::getenv("KYTY_RENDER_RESOLUTION");
	const RR::Choice c       = RR::Parse(rr);
	const int        resize  = RR::TierPatchFor(c);
	const bool       resized = resize > 0 && ResizeTier3(base, size, resize);
	{
		std::scoped_lock lock(g_mutex);
		g_base      = base;
		g_status    = 1;
		g_choice    = c;
		g_patched_h = resized ? resize : 0;
		g_wake      = true;
	}
	::printf("render fixed tier: Astro Bot 01.019.000, settings pointer at 0x%llx, KYTY_RENDER_RESOLUTION=%s%s\n",
	         static_cast<unsigned long long>(base + kSettings), rr != nullptr ? rr : "",
	         c.kind != RR::Kind::Fixed ? "" : resize > 0 && !resized ? " (tier 3 not resized: this start holds nothing)" : " (held once the game's settings exist)");
	if (resized) {
		::printf("render fixed tier: tier 3 resized to %dx%d at start (15 writes; was 3328x1872)\n", RR::TierWidth(3, resize), resize);
	}
	std::fflush(stdout);
	std::thread(Worker).detach();
}

Info State() {
	std::scoped_lock lock(g_mutex);
	Info i      = g_last;
	i.status    = g_status;
	i.patched_h = g_patched_h;
	i.held   = g_held;
	i.kind   = static_cast<int>(g_choice.kind);
	i.value  = g_choice.value;
	return i;
}

void Request(int kind, int value) {
	{
		std::scoped_lock lock(g_mutex);
		if (g_status != 1) return;
		g_choice = {static_cast<RR::Kind>(kind), value};
		g_wake   = true;
	}
	g_cv.notify_one();
}

} // namespace Loader::RenderFixedTier
