#include "loader/renderStepTable.h"

#include "loader/renderResolution.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

// Wolverine 01.001.005 (PPSA03671), the user's executable, analysed statically and on the box (ISSUES.md 2026-12-11,
// Wolverine rows). RVAs from the executable's base:
// - The DRS controller (function 0x3f02f10, called per frame) moves the live step (u32 0x9b7ba54) between
//   min = base[sel] and max = base[sel] + count[sel] - 1, from timings. Writing the step does not hold: the controller
//   walks it back within about 0.15 s.
// - Its settings block (i32 at 0xbeab128): +0 enable (>= 2), +4 count with DRS off, +8 / +0xc count for sel 0 / 1,
//   +0x10 / +0x14 base for sel 0 / 1, +0x18 / +0x1c / +0x20 fixed-level offset (DRS off / sel 0 / sel 1), +0x24 u8 sel.
//   DRS on: u32 0xbeaaff0. Seen on the box: 9, 6, 9, 6, 0, 3, 3, 5, 3; sel 1 and DRS on from 7 s.
// - The game's own fixed path: with u8 0xbeab728 != 0 the controller skips its timing logic and sets
//   step = base[sel] + clamp(level + offset[sel], 0, count[sel] - 1), level = i32 0xbeab72c (the test at 0x3f02fff:
//   cmp byte [rip+disp32], 0). On the box (1 run, title/menu scene, 1440p output): level -3 and flag 1 held step 3
//   (2560x1440) for 40 s, level 0 step 6 (1920x1080) to the end.
// - Resolution table 0x9b7e7d0: 11 rows of 20 bytes (u32 w, u32 h, three floats), 3840x2160 .. 1664x936; step s
//   renders row s + 2.
// Kyty writes the flag and the level for a Scale or Fixed choice (direct stores into the guest's memory, which is this
// process's, at addresses inside the module's mapping checked at Setup), re-applies them every 500 ms if the game changed
// them, and follows a change of sel; Game gives the flag and level back as they were before Kyty's first write.
// Not covered: sel 0 and the 4K output were not run on the box; whether the game resets the flag itself (menus, a mode
// switch, cutscenes) is not known (each re-apply is logged); DRS off (the fixed path's own branch for it) is left alone.
namespace Loader::RenderStepTable {
namespace {
namespace RR = RenderResolution;

constexpr uint64_t kCtrlFlagTest = 0x3f02fff; // in the DRS controller: cmp byte [rip+disp32], 0 (80 3d disp32 00)
constexpr uint64_t kFixedFlag    = 0xbeab728; // u8
constexpr uint64_t kFixedLevel   = 0xbeab72c; // i32
constexpr uint64_t kBlock        = 0xbeab128; // i32[9] + u8 sel at +0x24
constexpr uint64_t kDrsOn        = 0xbeaaff0; // u32
constexpr uint64_t kStep         = 0x9b7ba54; // u32
constexpr uint64_t kTable        = 0x9b7e7d0; // 11 rows of 20 bytes
constexpr int      kTableRows    = static_cast<int>(std::size(RR::kStepHeights));
constexpr char     kTitle[]      = "PPSA03671";
constexpr int      kLogMax       = 200; // re-apply lines; then one line that further ones are not logged
constexpr auto     kTick         = std::chrono::milliseconds(500);

std::mutex              g_mutex;
std::condition_variable g_cv;
uint64_t                g_base   = 0; // set once at Setup (status 1), before the worker starts
int                     g_status = 0;
RR::Choice              g_choice;      // the choice in effect
bool                    g_wake = false;
bool                    g_held = false; // Kyty's flag and level are in place
bool                    g_saved = false;
uint8_t                 g_saved_flag  = 0; // the game's flag and level before Kyty's first write
int32_t                 g_saved_level = 0;
int                     g_logged      = 0;

template <typename T>
volatile T* At(uint64_t rva) {
	return reinterpret_cast<volatile T*>(g_base + rva);
}

struct Mode {
	bool        ready = false;
	int         sel   = -1;
	RR::StepMode m;
};
// The game's settings block now: the current mode's range, when it is one this backend understands.
Mode ReadMode() {
	Mode       r;
	const auto blk = At<int32_t>(kBlock);
	const int  sel = *reinterpret_cast<volatile uint8_t*>(g_base + kBlock + 0x24);
	// 0xbeaaff0 == 0 is Fidelity (and the title screen), upscaled to 2160 lines: its steps start at 0 with a count and an
	// offset of their own (+4, +0x18), and the game's dynamic resolution runs there too: 936 -> 1872 lines, a step every
	// 7 frames (2026-12-22). The fixed path serves it the same way (0x3f0301c .. 0x3f033ab).
	const bool own = *At<uint32_t>(kDrsOn) != 0;
	r.sel          = own ? sel : kSelFidelity;
	if (blk[0] < 2 || (own && sel != 0 && sel != 1)) return r;
	r.m     = own ? RR::StepMode {blk[4 + sel], blk[2 + sel], blk[7 + sel]} : RR::StepMode {0, blk[1], blk[6]};
	r.ready = RR::StepModeOk(r.m);
	return r;
}

void Log(const char* what, const Mode& md, int step, int32_t level) {
	if (g_logged > kLogMax) return;
	if (g_logged++ == kLogMax) {
		::printf("render step table: further re-apply lines not logged\n");
	} else {
		::printf("render step table: %s: %s, sel %d (steps %d..%d), step %d = %dx%d, level %d\n", what, RR::Key(g_choice).c_str(),
		         md.sel, md.m.base, RR::StepBottom(md.m), step, RR::StepWidth(step), RR::StepHeight(step), level);
	}
	std::fflush(stdout);
}

// Gives the step back to the game's DRS: its flag and level as they were before Kyty's first write.
void Release(const char* why) {
	*At<int32_t>(kFixedLevel) = g_saved_level;
	*At<uint8_t>(kFixedFlag)  = g_saved_flag;
	::printf("render step table: released (%s): flag %u, level %d restored\n", why, g_saved_flag, g_saved_level);
	std::fflush(stdout);
	g_held = g_saved = false;
}

// Under g_mutex.
void Tick() {
	const Mode md   = ReadMode();
	const bool want = g_choice.kind == RR::Kind::Scale || g_choice.kind == RR::Kind::Fixed;
	if (!want || !md.ready) {
		if (g_held) Release(!want ? "Game" : "the game's mode is not one understood here");
		return;
	}
	const int     step  = RR::StepFor(g_choice, md.m);
	const int32_t level = RR::StepLevel(md.m, step);
	auto*         flag  = At<uint8_t>(kFixedFlag);
	auto*         lvl   = At<int32_t>(kFixedLevel);
	if (!g_saved) {
		g_saved_flag  = *flag;
		g_saved_level = *lvl;
		g_saved       = true;
	}
	if (*flag != 1 || *lvl != level) {
		const bool again = g_held;
		*lvl             = level;
		*flag            = 1;
		g_held           = true;
		Log(again ? "re-applied" : "held", md, step, level);
	}
}

void Worker() {
	std::unique_lock lock(g_mutex);
	for (;;) {
		const bool active = g_held || g_choice.kind == RR::Kind::Scale || g_choice.kind == RR::Kind::Fixed;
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
	const char* off = std::getenv("KYTY_RENDER_STEP_TABLE");
	if (base == 0 || (off != nullptr && std::strcmp(off, "0") == 0)) return;
	const bool wolverine = TitleOfMenu() == kTitle;
	bool       ok        = kTable + 20ull * kTableRows <= size && kBlock + 0x28 <= size && kFixedLevel + 4 <= size &&
	              kCtrlFlagTest + 7 <= size && kStep + 4 <= size && kDrsOn + 4 <= size;
	if (ok) {
		const auto* p   = reinterpret_cast<const uint8_t*>(base + kCtrlFlagTest);
		int32_t     rel = 0;
		std::memcpy(&rel, p + 2, 4);
		ok = p[0] == 0x80 && p[1] == 0x3d && p[6] == 0x00 && kCtrlFlagTest + 7 + static_cast<int64_t>(rel) == kFixedFlag;
		// The game's own table, or that table with every step above one size cut to it (wolverine-render-preset.py --live).
		int cap = 0;
		for (int i = 0; ok && i < kTableRows; i++) {
			uint32_t wh[2] {};
			std::memcpy(wh, reinterpret_cast<const uint8_t*>(base + kTable + 20ull * i), 8);
			if (i == 0) cap = static_cast<int>(wh[1]);
			const bool cut = RR::kStepHeights[i] > cap;
			ok = wh[1] == static_cast<uint32_t>(cut ? cap : RR::kStepHeights[i]) &&
			     wh[0] == static_cast<uint32_t>(cut ? cap * 16 / 9 : RR::kStepWidths[i]);
		}
	}
	if (!ok) {
		if (wolverine) {
			std::scoped_lock lock(g_mutex);
			g_status = -1;
			::printf("render step table: this executable is not Wolverine 01.001.005 as analysed (DRS controller or resolution "
			         "table differ): the Render resolution rows are not available for this version\n");
		}
		return;
	}
	const char* rr = std::getenv("KYTY_RENDER_RESOLUTION");
	{
		std::scoped_lock lock(g_mutex);
		g_base   = base;
		g_status = 1;
		g_choice = RR::Parse(rr);
		g_wake   = true;
	}
	::printf("render step table: fixed path at 0x%llx (Wolverine 01.001.005), KYTY_RENDER_RESOLUTION=%s%s\n",
	         static_cast<unsigned long long>(base + kFixedFlag), rr != nullptr ? rr : "",
	         RR::Parse(rr).kind == RR::Kind::Scale || RR::Parse(rr).kind == RR::Kind::Fixed ? " (held once the game's mode is set)" : "");
	std::fflush(stdout);
	std::thread(Worker).detach();
}

Info State() {
	std::scoped_lock lock(g_mutex);
	Info i;
	i.status = g_status;
	i.kind   = static_cast<int>(g_choice.kind);
	i.value  = g_choice.value;
	if (g_status != 1) return i;
	const Mode md = ReadMode();
	i.ready       = md.ready;
	i.sel         = md.sel;
	i.base        = md.m.base;
	i.count       = md.m.count;
	i.offset      = md.m.offset;
	const auto s  = *At<uint32_t>(kStep);
	i.step        = s < static_cast<uint32_t>(RR::kStepCount) ? static_cast<int>(s) : -1;
	i.held        = g_held;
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

void Refresh() {
	std::scoped_lock lock(g_mutex);
	if (g_status == 1) Tick();
}

} // namespace Loader::RenderStepTable
