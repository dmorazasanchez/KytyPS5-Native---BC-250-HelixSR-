#ifndef KYTY_LOADER_RENDER_RESOLUTION_H_
#define KYTY_LOADER_RENDER_RESOLUTION_H_

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

// The Home menu's "Render resolution" rows (Game / Scale / Fixed) and the Decky plugin's: one choice per game, kept in
// the game's menu file as KYTY_RENDER_RESOLUTION (the run script passes it on; the env file's line wins):
//   game        what the game does on a PS5 (its own render size, or its own dynamic resolution)
//   scale:<N>   N percent of the game's own size in its current graphics mode (kScaleSteps)
//   fixed:<H>   a render height of H lines at the current output, in every mode (kFixedHeights)
//   no line     the title default (Default): as before this choice existed
// A game with dynamic resolution (DRS) takes the value as an upper limit: its mode can allow less.
// A DRS title whose backend sets the lower limit too (PPSA07631: loader/renderDrsBounds.h) takes ",min:<H>" after any of
// them ("game,min:720", "scale:75,min:540"): the lowest render height, one of kFloorHeights; without it the game's own.
// Other backends ignore it.
// Backends: PPSA38500 01.002.001's live render scale (runtimeLinker.cpp, loader/liveRenderScale.h) and Ghost of Yotei's
// mapped resolution table (nativeUpscaler.cpp). Pure logic here, shared by the menu, the backends and the unit test.
namespace RenderResolution {

enum class Kind : int { Default = 0, Game = 1, Scale = 2, Fixed = 3 };

struct Choice {
	Kind kind  = Kind::Default;
	int  value = 0; // Scale: percent; Fixed: height in lines
	int  floor = 0; // DRS lower limit, a height in kFloorHeights; 0: the game's own

	bool operator==(const Choice& o) const { return kind == o.kind && value == o.value && floor == o.floor; }
	bool operator!=(const Choice& o) const { return !(*this == o); }
};

// Percent of the game's own size, largest first. Above 100 only where the game's memory plan allows it (PPSA38500 with
// its ultra-quality budget patch); a DRS title's mode caps it at 100 anyway.
constexpr int kScaleSteps[] = {150, 115, 100, 90, 85, 80, 75, 67, 60, 50};
// Render heights, largest first. All are levels of Ghost of Yotei's 128x72 grid (2160 - 72 * level): 0, 5, 7, 10, 12,
// 15, 20.
constexpr int kFixedHeights[] = {2160, 1800, 1656, 1440, 1296, 1080, 720};
// Lower limits a DRS title's floor row offers, largest first (Saros: its PS5 floor is 900p; 450p is what Scale 50 %
// gave it before the floor had a row of its own).
constexpr int kFloorHeights[] = {1296, 1080, 900, 810, 720, 648, 540, 450};
// Wolverine 01.001.005's resolution table (RVA 0x9b7e7d0, 20-byte rows: u32 width, u32 height, three floats), largest
// first; its DRS step s renders row s + kStepRow. Fixed heights there are these rows' (a step table, below).
constexpr int kStepWidths[]  = {3840, 3584, 3328, 3072, 2816, 2560, 2304, 2048, 1920, 1792, 1664};
constexpr int kStepHeights[] = {2160, 2016, 1872, 1728, 1584, 1440, 1296, 1152, 1080, 1008, 936};
constexpr int kStepRow       = 2;
// Astro Bot 01.019.000's render tiers that its own Fixed Resolution setting holds (loader/renderFixedTier.h), largest
// first: tiers 4, 3, 2 (tiers 1 and 0 post-process at 2432x1368 and are not offered). 1368 is the PS5's gameplay cap.
constexpr int kTierHeights[] = {2160, 1872, 1368};
// The heights between them: tier 3 resized at start (W = H * 16 / 9, all of kFixedHeights below 2160), then held.
constexpr int kTierPatchHeights[] = {1800, 1656, 1440, 1296, 1080, 720};
// Astro Bot's Fixed heights, largest first: its tiers and the resized tier 3's.
constexpr int kTierOffered[] = {2160, 1872, 1800, 1656, 1440, 1368, 1296, 1080, 720};

inline bool InList(const int* list, size_t n, int v) {
	for (size_t i = 0; i < n; i++) {
		if (list[i] == v) return true;
	}
	return false;
}

// ",min:<H>" at the end of a value: H when it is one of kFloorHeights, else 0. `len` gets the length before it.
inline int ParseFloor(const char* v, size_t* len) {
	const char* m = v != nullptr ? std::strstr(v, ",min:") : nullptr;
	if (len != nullptr) *len = v == nullptr ? 0 : m != nullptr ? static_cast<size_t>(m - v) : std::strlen(v);
	if (m == nullptr) return 0;
	char*      end = nullptr;
	const long h   = std::strtol(m + 5, &end, 10);
	return end != m + 5 && *end == '\0' && InList(kFloorHeights, std::size(kFloorHeights), static_cast<int>(h)) ? static_cast<int>(h) : 0;
}

// "game", "scale:<N>" with N in kScaleSteps, "fixed:<H>" with H in kFixedHeights, kStepHeights or kTierHeights, each
// with an optional ",min:<H>" (ParseFloor); anything else is Default.
inline Choice ParseBase(const char* v);
inline Choice Parse(const char* v) {
	size_t      len   = 0;
	const int   floor = ParseFloor(v, &len);
	if (v == nullptr) return {};
	const std::string base(v, len);
	Choice            c = ParseBase(base.c_str());
	if (c.kind != Kind::Default) c.floor = floor;
	return c;
}
inline Choice ParseBase(const char* v) {
	Choice c;
	if (v == nullptr) return c;
	if (std::strcmp(v, "game") == 0) {
		c.kind = Kind::Game;
		return c;
	}
	const bool scale = std::strncmp(v, "scale:", 6) == 0;
	const bool fixed = std::strncmp(v, "fixed:", 6) == 0;
	if (!scale && !fixed) return c;
	char*      end = nullptr;
	const long n   = std::strtol(v + 6, &end, 10);
	if (end == v + 6 || *end != '\0') return c;
	if (scale && InList(kScaleSteps, std::size(kScaleSteps), static_cast<int>(n))) {
		c.kind  = Kind::Scale;
		c.value = static_cast<int>(n);
	} else if (fixed && (InList(kFixedHeights, std::size(kFixedHeights), static_cast<int>(n)) ||
	                     InList(kStepHeights, std::size(kStepHeights), static_cast<int>(n)) ||
	                     InList(kTierHeights, std::size(kTierHeights), static_cast<int>(n)))) {
		c.kind  = Kind::Fixed;
		c.value = static_cast<int>(n);
	}
	return c;
}

// The menu file's value ("" for Default: no line; with a floor, Default is written as "game").
inline std::string Key(const Choice& c) {
	std::string k;
	switch (c.kind) {
		case Kind::Game: k = "game"; break;
		case Kind::Scale: k = "scale:" + std::to_string(c.value); break;
		case Kind::Fixed: k = "fixed:" + std::to_string(c.value); break;
		default: k = c.floor > 0 ? "game" : ""; break;
	}
	if (c.floor > 0) k += ",min:" + std::to_string(c.floor);
	return k;
}

inline const char* KindName(Kind k) {
	return k == Kind::Scale ? "Scale" : k == Kind::Fixed ? "Fixed" : "Game";
}

// Left / Right on the first row: Game -> Scale -> Fixed -> Game (Default steps as from Game).
inline Kind StepKind(Kind k, int step) {
	const int at = k == Kind::Scale ? 1 : k == Kind::Fixed ? 2 : 0;
	const int to = (at + (step < 0 ? 2 : 1)) % 3;
	return to == 1 ? Kind::Scale : to == 2 ? Kind::Fixed : Kind::Game;
}

// The steps of a list (largest first) that are at most `max`.
inline std::vector<int> Upto(const int* list, size_t n, int max) {
	std::vector<int> out;
	for (size_t i = 0; i < n; i++) {
		if (list[i] <= max) out.push_back(list[i]);
	}
	return out;
}
inline std::vector<int> ScaleSteps(int max_percent) {
	return Upto(kScaleSteps, std::size(kScaleSteps), max_percent);
}
inline std::vector<int> FixedHeights(int max_height) {
	return Upto(kFixedHeights, std::size(kFixedHeights), max_height);
}

// The step of `list` (largest first) at `value`, or the largest one not above it, or the smallest.
inline int Snap(const std::vector<int>& list, int value) {
	for (int v: list) {
		if (v <= value) return v;
	}
	return list.empty() ? value : list.back();
}

// Right (step > 0): the next larger value; Left: the next smaller one. No wrap: a step is one change of the game's
// render size (a reset in PPSA38500). A value not in the list steps from where it would be.
inline int StepValue(const std::vector<int>& list, int value, int step) {
	if (list.empty()) return value;
	if (step > 0) {
		int up = value;
		for (int v: list) {
			if (v > value) up = v; // (largest first: the last one above is the next larger)
		}
		return up;
	}
	for (int v: list) {
		if (v < value) return v;
	}
	return value;
}

// ---- A table of render levels (Ghost of Yotei: 128x72 steps down from 3840x2160, 0..24) ----
constexpr int kLevelLowest = 24;
inline int LevelHeight(int level) {
	return 2160 - 72 * level;
}
// The level whose height is the nearest not above `h` (the asked size is a limit, never exceeded).
inline int LevelForHeight(int h) {
	if (h >= 2160) return 0;
	const int l = (2160 - h + 71) / 72;
	return l > kLevelLowest ? kLevelLowest : l;
}
// The level for a choice on a table whose current mode's best level is `best` (-1 unknown: 0), at an upscaler target
// whose top level is `top` (0 at 4K): Scale is a percent of the mode's best size, Fixed a height. Never above the mode's
// best (the game clamps to it anyway) nor the target. -1 for Game and Default (no override from this choice).
inline int LevelFor(const Choice& c, int best, int top) {
	const int b = best < 0 ? 0 : best;
	int       l = -1;
	if (c.kind == Kind::Fixed) {
		l = LevelForHeight(c.value);
	} else if (c.kind == Kind::Scale) {
		l = LevelForHeight(static_cast<int>(std::lround(LevelHeight(b) * c.value / 100.0)));
	} else {
		return -1;
	}
	if (l < b) l = b;
	if (l < top) l = top;
	return l;
}

// ---- A step table with a range per graphics mode (Wolverine 01.001.005: loader/renderStepTable.cpp) ----
// The game's DRS controller moves its step between base and base + count - 1 of the current mode (its settings block's
// sel); step s renders kStepHeights[s + kStepRow]. With its fixed-path flag set it holds
// step = base + clamp(level + offset, 0, count - 1) instead (StepOfLevel), which is what the backend writes.
struct StepMode {
	int base = 0, count = 0, offset = 0;
};
constexpr int kStepCount = static_cast<int>(std::size(kStepHeights)) - kStepRow; // steps 0..8
inline bool StepModeOk(const StepMode& m) {
	return m.count >= 1 && m.base >= 0 && m.base + m.count <= kStepCount;
}
inline int StepHeight(int step) {
	return step >= 0 && step < kStepCount ? kStepHeights[step + kStepRow] : 0;
}
inline int StepWidth(int step) {
	return step >= 0 && step < kStepCount ? kStepWidths[step + kStepRow] : 0;
}
inline int StepBottom(const StepMode& m) {
	return m.base + m.count - 1;
}
// The mode's heights, largest first (its best step, base, first).
inline std::vector<int> StepHeightsOf(const StepMode& m) {
	std::vector<int> out;
	for (int s = m.base; StepModeOk(m) && s <= StepBottom(m); s++) out.push_back(StepHeight(s));
	return out;
}
// Fixed: the mode's step with the largest height not above `h`; none that low: the mode's lowest step.
inline int StepForHeight(const StepMode& m, int h) {
	if (!StepModeOk(m)) return -1;
	for (int s = m.base; s <= StepBottom(m); s++) {
		if (StepHeight(s) <= h) return s;
	}
	return StepBottom(m);
}
// Scale: the mode's step nearest to `percent` (above 100 counts as 100) of its best height; a tie takes the larger.
inline int StepForScale(const StepMode& m, int percent) {
	if (!StepModeOk(m)) return -1;
	const double want = StepHeight(m.base) * (percent > 100 ? 100 : percent) / 100.0;
	int          best = m.base;
	for (int s = m.base; s <= StepBottom(m); s++) {
		if (std::fabs(StepHeight(s) - want) < std::fabs(StepHeight(best) - want)) best = s;
	}
	return best;
}
// The step a choice holds in a mode; -1 for Game and Default (the game's own DRS) or a mode not understood.
inline int StepFor(const Choice& c, const StepMode& m) {
	if (c.kind == Kind::Fixed) return StepForHeight(m, c.value);
	if (c.kind == Kind::Scale) return StepForScale(m, c.value);
	return -1;
}
// The fixed path's level that holds `step` (inside the mode), and the step the game takes from a level.
inline int StepLevel(const StepMode& m, int step) {
	return step - m.base - m.offset;
}
inline int StepOfLevel(const StepMode& m, int level) {
	int i = level + m.offset;
	if (i < 0) i = 0;
	if (i > m.count - 1) i = m.count - 1;
	return m.base + i;
}

// ---- A continuous scale (PPSA38500: render size = output * scale, scale in [0.2, 1]) ----
// The scale the rows' percentages and Game refer to: the game's own. A start with a Kyty upscaler has the setter patched
// to its render preset's scale (gamePatch.cpp, KYTY_RENDER_PRESET_PATCH), which the run script already picked from this
// row (gaps.md G39); taking that as the base applied the percent twice (Scale 50 % running 720p was labelled
// "100 % · 720p", 50 % came to 432p: gaps.md G61). With the patch the base is the PS5's shipped scale.
inline double BaseScale(double setter_scale, double ps5_scale, bool preset_patched) {
	return preset_patched && ps5_scale > 0 ? ps5_scale : setter_scale;
}
// The scale for a choice: Scale is a percent of the game's start scale, Fixed a height at `output_h`; Game and Default
// the game's start scale. Kept inside [0.2, max_scale].
inline double ScaleFor(const Choice& c, double game_scale, double max_scale, int output_h) {
	double s = game_scale;
	if (c.kind == Kind::Scale) s = game_scale * c.value / 100.0;
	if (c.kind == Kind::Fixed && output_h > 0) s = static_cast<double>(c.value) / output_h;
	if (s > max_scale) s = max_scale;
	if (s < 0.2) s = 0.2;
	return s;
}
inline int HeightOf(double scale, int output_h) {
	return static_cast<int>(std::lround(scale * output_h));
}
// The largest percent of the game's scale the memory plan takes (max_scale / game_scale), as a step limit.
inline int MaxPercent(double game_scale, double max_scale) {
	return game_scale > 0 ? static_cast<int>(std::floor(max_scale / game_scale * 100.0 + 0.5)) : 100;
}

// ---- Labels ----
// The DLSS ratio name for a render height at an upscaler target height (HLX labels), else nullptr. The ratios the
// render presets use: 1.0, 1.3, 1.5, 1.7, 2.0, 3.0 (target / render), within 3 %.
inline const char* DlssName(int render_h, int target_h) {
	if (render_h <= 0 || target_h <= 0) return nullptr;
	static constexpr struct {
		double      ratio;
		const char* name;
	} kRatios[] = {{1.0, "DLAA"}, {1.3, "Ultra Quality"}, {1.5, "Quality"}, {1.7, "Balanced"}, {2.0, "Performance"}, {3.0, "Ultra Performance"}};
	const double r = static_cast<double>(target_h) / render_h;
	for (const auto& d: kRatios) {
		if (std::fabs(r / d.ratio - 1.0) <= 0.03) return d.name;
	}
	return nullptr;
}

// The second row's value: always the resulting height. "75 % · 1350p", "1440p"; "up to " for a DRS title; " (PS5)"
// when it is the game's own size; the DLSS ratio name with HLX.
inline std::string ValueLabel(const Choice& c, int height, bool drs, int ps5_h, const char* dlss) {
	std::string s;
	if (c.kind == Kind::Scale) s = std::to_string(c.value) + " % \xc2\xb7 ";
	if (drs) s += "up to ";
	s += std::to_string(height) + "p";
	if (ps5_h > 0 && height == ps5_h) s += " (PS5)";
	if (dlss != nullptr) s += std::string(" \xc2\xb7 ") + dlss;
	return s;
}

// ---- Astro Bot 01.019.000's render tiers (0 1920x1080, 1 and 2 2432x1368, 3 3328x1872, 4 3840x2160) ----
// `patched_h`: the height tier 3 was resized to at this start (0: its own 1872).
inline int TierHeight(int tier, int patched_h = 0) {
	constexpr int h[] = {1080, 1368, 1368, 1872, 2160};
	if (tier == 3 && patched_h > 0) return patched_h;
	return tier >= 0 && tier < 5 ? h[tier] : 0;
}
inline int TierWidth(int tier, int patched_h = 0) {
	constexpr int w[] = {1920, 2432, 2432, 3328, 3840};
	if (tier == 3 && patched_h > 0) return patched_h * 16 / 9;
	return tier >= 0 && tier < 5 ? w[tier] : 0;
}
// The height tier 3 is resized to at start for a choice (0: none; a tier's own height or not Fixed).
inline int TierPatchFor(const Choice& c) {
	return c.kind == Kind::Fixed && InList(kTierPatchHeights, std::size(kTierPatchHeights), c.value) ? c.value : 0;
}
// The tier that holds a Fixed height in this run, tier 3 resized to `patched_h` at start (0: not resized); -1: none in
// this run (a height between the tiers other than the one tier 3 has: from the next start).
inline int TierNow(int height, int patched_h) {
	if (height == 2160) return 4;
	if (height == 1368) return 2;
	return height == (patched_h > 0 ? patched_h : 1872) ? 3 : -1;
}

// ---- A render size written at start (loader/renderModeTable.h): Demon's Souls 01.007.000's display-mode table, Gran
// Turismo 7 01.710.000's render-size immediates; no dynamic resolution. Scale is a percent of the game's own height
// (Demon's Souls: its Performance mode's), Fixed one of kFixedHeights.
constexpr int kModeTableHeight = 1440; // the Performance mode's render height (2560x1440 -> 3840x2160 on a PS5)

// 16:9 width for a height, a multiple of 8 (1440 -> 2560, 968 -> 1720).
inline int ModeTableWidth(int h) {
	return h * 16 / 9 / 8 * 8;
}
// GT7: 16:9 width for a height, to the nearest multiple of 16 (its checkerboard halves it; 1448 -> 2576).
inline int Gt7Width(int h) {
	return static_cast<int>(std::lround(h * 16.0 / 9.0 / 16.0)) * 16;
}
// The render height a choice writes (0: none, the game's own sizes). Scale: N % of `base`, to a multiple of 8.
inline int ModeTableHeight(const Choice& c, int base) {
	if (c.kind == Kind::Fixed) return InList(kFixedHeights, std::size(kFixedHeights), c.value) ? c.value : 0;
	if (c.kind == Kind::Scale && c.value > 0) return static_cast<int>(std::lround(base * c.value / 100.0 / 8.0)) * 8;
	return 0;
}

// The status line under the rows, from what Kyty knows (0 / empty: unknown, left out):
// "Game mode: <mode> · PS5 renders <h>p (dynamic <lo>-<hi>) · now <h>p".
inline std::string StatusLine(const std::string& mode, int ps5_h, bool ps5_upto, int dyn_lo, int dyn_hi, int now_h) {
	std::vector<std::string> parts;
	if (!mode.empty()) parts.push_back("Game mode: " + mode);
	if (ps5_h > 0 || (dyn_lo > 0 && dyn_hi > 0)) {
		std::string p = "PS5 renders ";
		if (ps5_h > 0) p += (ps5_upto ? "up to " : "") + std::to_string(ps5_h) + "p";
		if (dyn_lo > 0 && dyn_hi > 0 && dyn_lo != dyn_hi) {
			p += (ps5_h > 0 ? " (dynamic " : "dynamic ") + std::to_string(dyn_lo) + "-" + std::to_string(dyn_hi) + (ps5_h > 0 ? ")" : "p");
		} else if (ps5_h <= 0 && dyn_hi > 0) {
			p += std::to_string(dyn_hi) + "p";
		}
		parts.push_back(p);
	}
	if (now_h > 0) parts.push_back("now " + std::to_string(now_h) + "p");
	std::string out;
	for (const auto& p: parts) {
		out += (out.empty() ? "" : " \xc2\xb7 ") + p;
	}
	return out;
}

} // namespace RenderResolution

#endif /* KYTY_LOADER_RENDER_RESOLUTION_H_ */
