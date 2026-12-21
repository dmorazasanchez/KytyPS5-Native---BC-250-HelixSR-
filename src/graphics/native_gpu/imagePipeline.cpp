#include "graphics/native_gpu/imagePipeline.h"

#include "graphics/native_gpu/imageOptionsCatalog.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <cstring>
#include <mutex>

// The resolver (imagePipeline.h). Pure: no engine state, no environment (the fallback store below is the one exception:
// a bounded list Kyty's parts report into). The rules mirror the engine's
// (image-pipeline-design.md section 4); where each one lives today is named at the rule.
namespace ImagePipeline {

namespace C = Catalog;
namespace RR = RenderResolution;

static_assert(std::size(C::kRows) == static_cast<size_t>(kRowCount), "imagePipeline.h RowKey and the catalog's rows");

namespace {

const C::Row& CatRow(RowKey k) {
	return C::kRows[static_cast<size_t>(k)];
}

std::string Code(const char* kind, RowKey row, const char* value) {
	return std::string(kind) + ":" + RowName(row) + "=" + value;
}

bool Has(const std::vector<int>& list, int v) {
	return std::find(list.begin(), list.end(), v) != list.end();
}

int Bucket(int h) { // the measured table's heights
	return h <= 1080 ? 1080 : h <= 1440 ? 1440 : 2160;
}

// The option of `row` whose value is `value`, its state (created on demand by Resolve).
OptionState& Opt(RowPlan& r, RowKey row, const char* value) {
	const int i = OptionIndex(row, value);
	static OptionState none;
	return i >= 0 && i < static_cast<int>(r.options.size()) ? r.options[static_cast<size_t>(i)] : none;
}

void Off(OptionState& o, std::string reason) {
	if (o.ok) { // the first reason found is the one shown
		o.ok     = false;
		o.reason = std::move(reason);
	}
}

const char* kUpscalerValues[] = {"game", "fsr3", "hlx_fsr4", "hlx_fsr4_full", "hlx_dlss_e"};
static_assert(std::size(kUpscalerValues) == static_cast<size_t>(Upscaler::Count));

} // namespace

// ---- catalog helpers ----
const char* EnvRowValue(unsigned env_set, RowKey k, const char* value) {
	if ((env_set & (1u << static_cast<unsigned>(k))) == 0 || value == nullptr || *value == '\0') return nullptr;
	return value;
}

unsigned EnvSetRows(const char* keys) {
	unsigned          bits = 0;
	const std::string list = std::string(",") + (keys != nullptr ? keys : "") + ",";
	for (int k = 0; k < kRowCount; k++) {
		const char* m = CatRow(static_cast<RowKey>(k)).menu_key;
		if (m != nullptr && *m != '\0' && list.find(std::string(",") + m + ",") != std::string::npos) bits |= 1u << static_cast<unsigned>(k);
	}
	return bits;
}
const char* RowName(RowKey k) {
	return k < RowKey::Count ? CatRow(k).key : "";
}
const char* RowLabel(RowKey k) {
	return k < RowKey::Count ? CatRow(k).label : "";
}
const char* RowGroup(RowKey k) {
	return k < RowKey::Count ? CatRow(k).group : "";
}
const char* RowDescription(RowKey k) {
	return k < RowKey::Count ? CatRow(k).description : "";
}
int OptionCount(RowKey k) {
	return k < RowKey::Count ? CatRow(k).option_count : 0;
}
const char* OptionValue(RowKey k, int i) {
	return i >= 0 && i < OptionCount(k) ? CatRow(k).options[i].value : "";
}
const char* OptionLabel(RowKey k, int i) {
	return i >= 0 && i < OptionCount(k) ? CatRow(k).options[i].label : "";
}
const char* OptionDescription(RowKey k, int i) {
	return i >= 0 && i < OptionCount(k) ? CatRow(k).options[i].description : "";
}
int OptionIndex(RowKey k, const std::string& value) {
	for (int i = 0; i < OptionCount(k); i++) {
		if (value == CatRow(k).options[i].value) return i;
	}
	return -1;
}

std::string ReasonText(const std::string& code) {
	const auto text = [](const char* c) -> std::string {
		for (const auto& r: C::kReasons) {
			if (std::strcmp(r.key, c) == 0) return r.text;
		}
		return c;
	};
	const auto replace = [](std::string s, const char* what, const std::string& with) {
		if (const auto at = s.find(what); at != std::string::npos) s.replace(at, std::strlen(what), with);
		return s;
	};
	const auto colon = code.find(':');
	const std::string kind = colon == std::string::npos ? code : code.substr(0, colon);
	if (kind == "memory") { // memory:+<MiB>
		return replace(text("memory"), "{mib}", code.substr(colon + 1 + (code.size() > colon + 1 && code[colon + 1] == '+' ? 1 : 0)));
	}
	if (kind == "needs" || kind == "not_with") { // <row>=<value>: the row's label and the option's
		const std::string rest = code.substr(colon + 1);
		const auto        eq   = rest.find('=');
		const std::string row = rest.substr(0, eq), value = eq == std::string::npos ? "" : rest.substr(eq + 1);
		for (int k = 0; k < kRowCount; k++) {
			const auto rk = static_cast<RowKey>(k);
			if (row != RowName(rk)) continue;
			std::string label = value;
			for (int i = 0; i < OptionCount(rk); i++) {
				if (value == CatRow(rk).options[i].key || value == CatRow(rk).options[i].value) label = OptionLabel(rk, i);
			}
			return replace(replace(text(kind.c_str()), "{row}", RowLabel(rk)), "{value}", label);
		}
		return code;
	}
	return text(code.c_str());
}

const char* WhenKey(When w) {
	return w == When::Live ? "live" : w == When::Apply ? "apply" : "next_start";
}
const char* WhenText(When w) {
	for (const auto& t: C::kWhen) {
		if (std::strcmp(t.key, WhenKey(w)) == 0) return t.text;
	}
	return "";
}

std::string CostText(RowKey k, const char* value, const std::string& title_id) {
	std::string here, other;
	for (const auto& c: C::kCosts) {
		if (std::strcmp(c.row, RowName(k)) != 0 || std::strcmp(c.option, value) != 0) continue;
		char line[256];
		std::string what;
		if (c.ms >= 0) {
			char b[32];
			std::snprintf(b, sizeof(b), "%.1f ms", c.ms);
			what = b;
		}
		if (c.mib >= 0) what += (what.empty() ? "+" : ", +") + std::to_string(c.mib) + " MiB";
		// Another title's cost names no title: the menu is the running game's (gaps.md G43; the catalog's "source" says which).
		const bool   mine = C::CanonicalTitle(title_id.c_str()) == std::string(c.title); // (a region's copy too)
		std::snprintf(line, sizeof(line), "%s (%s, n=%d)", what.c_str(), c.what, c.n);
		std::string& to   = mine ? here : other;
		if (to.empty()) to = line; // the first entry per title (bounded text)
	}
	if (!here.empty()) return "Measured here: " + here + ".";
	if (!other.empty()) return "Not measured on this game; on another: " + other + ".";
	return "";
}

// ---- values ----
Upscaler UpscalerOf(const std::string& value) {
	for (int i = 0; i < static_cast<int>(Upscaler::Count); i++) {
		if (value == kUpscalerValues[i]) return static_cast<Upscaler>(i);
	}
	return Upscaler::Game;
}
const char* UpscalerValue(Upscaler u) {
	return u < Upscaler::Count ? kUpscalerValues[static_cast<int>(u)] : "game";
}
FrameGen FrameGenOf(const std::string& value) {
	if (value == "fsr3_dynamic") return FrameGen::Fsr3Dynamic;
	if (value == "fsr3" || value == "auto") return FrameGen::Fsr3;
	if (value == "mako") return FrameGen::Mako;
	if (value == "mako_dynamic") return FrameGen::MakoDynamic;
	if (value == "lsfg") return FrameGen::Lsfg;
	return FrameGen::Off;
}
int SharpenOf(const std::string& value) {
	if (value == "off") return 0;
	char*      end = nullptr;
	const long n   = std::strtol(value.c_str(), &end, 10);
	return !value.empty() && end != nullptr && *end == '\0' && n >= 1 && n <= 10 ? static_cast<int>(n) : -1;
}
std::string SharpenValue(int s) {
	return s < 0 ? "game" : s == 0 ? "off" : std::to_string(std::min(s, 10));
}
int SharpenFromUpscalerSharpness(const std::string& value) { // as nativeUpscaler.cpp SharpnessFromKey
	if (value == "off") return 0;
	char*        end = nullptr;
	const double x   = std::strtod(value.c_str(), &end);
	if (value.empty() || end == value.c_str() || !std::isfinite(x) || x < 0.0 || x > 1.0) return -1;
	return static_cast<int>(std::lround(x * 10.0));
}
const char* SharpenTarget(int step, bool kyty_upscaler) {
	return step < 0 ? "game" : step == 0 ? "off" : kyty_upscaler ? "upscaler" : "cas";
}
int StartSharpen(const char* sharpen, const char* upscaler, const char* up_sharpness, const char* postfx) {
	const auto set = [](const char* v) { return v != nullptr && *v != '\0'; };
	if (set(sharpen)) return SharpenOf(sharpen);
	const bool kyty = set(upscaler) && UpscalerOf(upscaler) != Upscaler::Game;
	if (set(up_sharpness) && (kyty || !set(postfx))) return SharpenFromUpscalerSharpness(up_sharpness);
	if (set(postfx)) return SharpenFromPostFx(std::atoi(postfx));
	return -1;
}
int SharpenFromPostFx(int v) {
	return v <= 0 ? -1 : std::clamp(static_cast<int>(std::lround(v / 10.0)), 1, 10);
}
int PostFxSharpen(int sharpen) {
	return sharpen <= 0 ? 0 : std::min(sharpen, 10) * 10;
}

RR::Choice PresetChoice(const std::string& preset, int ps5_h, const std::vector<int>& scales) {
	for (const auto& p: C::kPresetHeights) {
		if (preset != p.preset) continue;
		if (ps5_h > 0 && (p.height * 100) % ps5_h == 0 && Has(scales, p.height * 100 / ps5_h)) {
			return {RR::Kind::Scale, p.height * 100 / ps5_h};
		}
		return {RR::Kind::Fixed, p.height};
	}
	return {};
}

// ---- the menu file ----
bool MigrateMenu(MenuLines* lines, int ps5_h) {
	if (lines == nullptr) return false;
	const auto find = [lines](const char* key) -> const std::string* {
		const std::string* v = nullptr;
		for (const auto& [k, val]: *lines) {
			if (k == key) v = &val; // the last line wins, as in the run script
		}
		return v;
	};
	const std::string* up_sharp = find("KYTY_UPSCALER_SHARPNESS");
	const std::string* cas      = find("KYTY_POSTFX_SHARPEN");
	// A former render preset moves only where its height is a Scale step of a known PS5 render height (ps5_h; today
	// PPSA38500's Live backend); elsewhere (Astro Bot's tiers) it stays as it is: the engine still reads it.
	const std::string* preset   = ps5_h > 0 ? find("KYTY_UPSCALE_PRESET") : nullptr;
	if (up_sharp == nullptr && cas == nullptr && preset == nullptr) return false;
	MenuLines add;
	if (find("KYTY_SHARPEN") == nullptr && (up_sharp != nullptr || cas != nullptr)) {
		const std::string* up = find("KYTY_UPSCALER");
		const auto         c  = [](const std::string* v) { return v != nullptr ? v->c_str() : nullptr; };
		add.emplace_back("KYTY_SHARPEN", SharpenValue(StartSharpen(nullptr, c(up), c(up_sharp), c(cas))));
	}
	if (preset != nullptr && find("KYTY_RENDER_RESOLUTION") == nullptr) {
		std::vector<int> scales(std::begin(RR::kScaleSteps), std::end(RR::kScaleSteps));
		const RR::Choice c = PresetChoice(*preset, ps5_h, scales);
		if (c.kind != RR::Kind::Default) add.emplace_back("KYTY_RENDER_RESOLUTION", RR::Key(c));
	}
	MenuLines out;
	for (auto& l: *lines) {
		if (l.first != "KYTY_UPSCALER_SHARPNESS" && l.first != "KYTY_POSTFX_SHARPEN" && (preset == nullptr || l.first != "KYTY_UPSCALE_PRESET")) {
			out.push_back(std::move(l));
		}
	}
	for (auto& l: add) out.push_back(std::move(l));
	*lines = std::move(out);
	return true;
}

// ---- memory ----
int UpscalerMiB(Upscaler u, int render_h, int output_h, bool fit) {
	if (u == Upscaler::Game || u >= Upscaler::Count) return -1;
	// HLX FSR 4.1.2 Full is not measured: Lite's table (the same helper, wire and context sizes).
	const char* key = u == Upscaler::Fsr4Full ? "hlx_fsr4" : UpscalerValue(u);
	int         out = Bucket(output_h > 0 ? output_h : 2160);
	int         in  = std::min(Bucket(render_h > 0 ? render_h : out), out);
	if (!fit) in = out = 2160; // the 4K layout
	for (const auto& f: C::kUpscalerMiB) {
		if (std::strcmp(f.option, key) == 0 && f.render == in && f.output == out) return f.mib;
	}
	return -1;
}

// ---- the resolver ----
Plan Resolve(const TitleCaps& caps, const ImageSettings& s, const DisplayState& disp, const MemBudget& mem) {
	Plan p;
	p.budget_mib = mem.budget_mib;
	for (int k = 0; k < kRowCount; k++) {
		auto& r = p.rows[static_cast<size_t>(k)];
		r.options.resize(static_cast<size_t>(OptionCount(static_cast<RowKey>(k))));
	}
	const bool kyty   = s.upscaler != Upscaler::Game;
	// A title with a PSSR route and no upscaler profile (PPSA07631): Kyty's upscalers run only on the route, so a Kyty
	// upscaler means PSSR (the run script exports the route for it; the Source row shows it, Standard greyed).
	const bool pssr_only = caps.pssr_path && !caps.profile;
	const bool pssr      = s.source == Source::Pssr || (pssr_only && kyty);
	// The upscaled image: the output row's height with a Kyty upscaler (nativeUpscaler.cpp TargetHeight), else the title's.
	const auto out_of = [&](Upscaler u, int output) { return u != Upscaler::Game && (output == 1800 || output == 1440) ? output : caps.output_h; };
	p.output_h        = out_of(s.upscaler, s.output);

	// What Kyty adds for a set of choices: the upscaler's footprint, frame generation, the PSSR route.
	struct Add {
		int  upscaler = 0, framegen = 0, source = 0;
		bool partial  = false;
		[[nodiscard]] int Total() const { return upscaler + framegen + source; }
	};
	const auto adds = [&](Upscaler u, int output, FrameGen fg, Source src) {
		Add a;
		if (u != Upscaler::Game && (caps.profile || pssr_only)) {
			const int m = UpscalerMiB(u, s.render_h, out_of(u, output), s.fit);
			a.upscaler  = std::max(m, 0);
			a.partial   = a.partial || m < 0;
		}
		a.framegen = fg == FrameGen::Fsr3 || fg == FrameGen::Fsr3Dynamic                                 ? C::kFrameGenFsr3MiB
		             : fg == FrameGen::Mako || fg == FrameGen::MakoDynamic ? C::kFrameGenMakoMiB // (dynamic: the same history and guides)
		             : fg == FrameGen::Lsfg                                ? C::kFrameGenLsfgMiB
		                                                                   : 0;
		a.source   = (src == Source::Pssr || pssr_only) && caps.pssr_path && u != Upscaler::Game ? C::kPssrMiB : 0;
		return a;
	};
	const Add now  = adds(s.upscaler, s.output, s.framegen, s.source);
	p.upscaler_mib = now.upscaler;
	p.framegen_mib = now.framegen;
	p.source_mib   = now.source;
	p.kyty_mib     = now.Total();
	p.mib_partial  = now.partial;
	// An option whose additions would not fit the title's budget (only where Kyty knows one; HlxNeedMiB's guard at
	// switching time stays the engine's).
	const auto memory = [&](OptionState& o, const Add& a) {
		o.mib = a.Total();
		if (mem.budget_mib >= 0 && a.Total() > mem.budget_mib) Off(o, "memory:+" + std::to_string(a.Total() - mem.budget_mib));
	};

	// -- Render resolution, its value, Lowest: a title with a render-size backend (gameMenu.cpp RrWhich) --
	{
		auto&      r     = p.Row(RowKey::Render);
		// A title whose render size comes only from its preset patches at start (no backend, e.g. one turned off in the
		// env file): Game / Fixed at the presets' heights, from the next start, so no render-size choice is lost (G15).
		const bool presets = caps.backend == Backend::None && caps.preset_rows;
		const bool shown   = caps.backend != Backend::None || presets;
		// Live where the backend changes the size during play (staged until Apply in the menu); the PSSR route takes
		// its render size at start (pssrUnlockInstall.h: the scale is written before guest entry), unless the live
		// render scale runs on it (KYTY_PSSR_LIVE, on by default; =0 turns it off).
		const When when = caps.backend_live && !(pssr && caps.pssr_path && kyty && !caps.pssr_live) ? When::Apply : When::NextStart;
		r.visible       = shown;
		r.when          = when;
		if (caps.backend_unavailable) r.reason = "no_hook";
		const RR::Kind kind = s.render.kind == RR::Kind::Default ? RR::Kind::Game : s.render.kind;
		r.selected          = kind == RR::Kind::Scale ? 1 : kind == RR::Kind::Fixed ? 2 : 0;
		for (auto& o: r.options) o.when = when;
		if (caps.backend == Backend::Tier || presets) Off(Opt(r, RowKey::Render, "scale"), "no_hook"); // (Fixed only)
		// The level table is the 4K output's: another output keeps the game's choice (nativeUpscaler.cpp ApplyLevel; G47 B9)
		if (caps.backend == Backend::Table && caps.output_h != 2160) {
			for (const char* k: {"scale", "fixed"}) Off(Opt(r, RowKey::Render, k), Code("needs", RowKey::Output, "game"));
		}
		auto& v   = p.Row(RowKey::RenderValue);
		v.visible = shown && !caps.backend_unavailable && kind != RR::Kind::Game;
		v.when    = when;
		auto& l   = p.Row(RowKey::Lowest);
		l.visible = shown && !caps.backend_unavailable && caps.backend == Backend::Bounds;
		l.when    = when;
	}

	// -- Upscaler: a title with a verified profile (nativeUpscaler.cpp TitleSupported) --
	{
		auto& r    = p.Row(RowKey::Upscaler);
		r.visible  = caps.profile || pssr_only;
		r.when     = pssr_only ? When::NextStart : When::Apply; // (the route installs at start)
		r.selected = static_cast<int>(s.upscaler);
		for (int i = 0; i < static_cast<int>(Upscaler::Count); i++) {
			const auto u = static_cast<Upscaler>(i);
			auto&      o = r.options[static_cast<size_t>(i)];
			o.when       = r.when;
			const bool hlx = u == Upscaler::Fsr4Lite || u == Upscaler::Fsr4Full || u == Upscaler::Dlss;
			if (hlx && !caps.hlx_missing.empty()) Off(o, caps.hlx_missing); // (the run script's hlx_setup: G47 A1)
			if (u == Upscaler::Fsr4Full && !caps.hlx_full) Off(o, "missing:hlx_full"); // (UpscalerAvailable)
			// HLX DLSS is built on each PC (kytyps5-setup-helix-dlss.sh): not during play, where it took PPSA38500 from 31 to
			// 27 fps and the box to 65 MB free for 25+ minutes (gaps.md G65), but before a game: the Decky plugin's Setup
			// tab, --setup-helix-dlss, or the run script at the next start.
			if (u == Upscaler::Dlss && !caps.hlx_dlss) Off(o, "missing:hlx_dlss");
			// HDR with a composite route that has no HDR pass: the title's own composite keeps its scene (G47 A2)
			if (u != Upscaler::Game && disp.hdr && caps.sdr_composite_only) Off(o, "sdr_only");
			// The PSSR route serves Kyty's upscalers only (pssrUnlockInstall.h): the game's own leaves nothing to take it.
			if (u == Upscaler::Game && pssr && caps.pssr_path) Off(o, Code("not_with", RowKey::Source, "pssr"));
			if (u != Upscaler::Game) memory(o, adds(u, s.output, s.framegen, s.source));
			// A profile shipped for another region's copy without a check there: usable, marked (gaps.md G18, G29).
			if (u != Upscaler::Game && caps.profile && caps.profile_untested && o.ok) o.note = "untested";
		}
	}

	// -- Image source: a PSSR path, and a Kyty upscaler to run on it (dependency: hidden otherwise) --
	{
		auto& r    = p.Row(RowKey::Source);
		r.visible  = caps.pssr_path && kyty;
		r.when     = When::NextStart;
		r.selected = pssr ? 1 : 0;
		for (auto& o: r.options) o.when = When::NextStart;
		if (pssr_only) Off(r.options[0], "no_hook"); // (Standard: no upscaler profile, nothing else to feed the upscaler)
		auto& o = Opt(r, RowKey::Source, "pssr");
		// pssrUnlockInstall.h: frame generation off, FSR 3 (fixed, dynamic or automatic), or MAKO FG with Kyty's
		// runtime; no output size.
		if ((s.framegen == FrameGen::Mako || s.framegen == FrameGen::MakoDynamic) && !s.mako_kyty) Off(o, Code("needs", RowKey::FrameGen, "off"));
		if (s.output == 1080) Off(o, Code("needs", RowKey::Output, "game")); // (1800 / 1440: the route's HLX output)
		if (!caps.pssr_path) Off(o, "no_hook");
		memory(o, adds(s.upscaler, s.output, s.framegen, Source::Pssr));
	}

	// -- Sharpening: every title (the upscaler's own with a Kyty upscaler, CAS otherwise), live --
	{
		auto& r    = p.Row(RowKey::Sharpen);
		r.visible  = true;
		r.when     = When::Live;
		r.selected = s.sharpen < 0 ? 0 : s.sharpen == 0 ? 1 : 1 + std::min(s.sharpen, 10);
	}

	// -- Despeckle: the composite route's clean-up, with an upscaler other than the game's (DespeckleApplies) --
	{
		auto& r    = p.Row(RowKey::Despeckle);
		r.visible  = caps.profile && caps.despeckle_route && kyty;
		r.when     = When::Live;
		r.selected = std::clamp(s.despeckle, 0, 2);
	}

	// -- Frame generation: FSR 3 needs the profile's guides; MAKO FG needs its package, any title (makoFrameGen.h); LSFG
	//    needs libkyty-lsfg.so and the user's Lossless.dll, any title, during play --
	{
		auto&      r    = p.Row(RowKey::FrameGen);
		const bool fsr3 = caps.profile && caps.fg_guides;
		r.visible       = fsr3 || caps.mako_package || caps.lsfg_missing.empty() || s.framegen != FrameGen::Off;
		r.when          = When::Apply;
		r.selected      = static_cast<int>(s.framegen);
		auto& off       = Opt(r, RowKey::FrameGen, "off");
		auto& f3        = Opt(r, RowKey::FrameGen, "fsr3");
		auto& dyn       = Opt(r, RowKey::FrameGen, "fsr3_dynamic");
		auto& mk        = Opt(r, RowKey::FrameGen, "mako");
		auto& md        = Opt(r, RowKey::FrameGen, "mako_dynamic");
		auto& lf        = Opt(r, RowKey::FrameGen, "lsfg");
		off.when        = When::Apply;
		// FSR 3 and MAKO FG switch during play both ways (gaps.md G67): the presenter frees one before it builds the other
		// (swapchain.cpp TryFrameGen). MAKO FG's own program (KYTY_MAKO_FG_HOST) shares a semaphore the device asks for at
		// start only: with it, MAKO from the next start unless it was chosen at start.
		f3.when  = When::Apply;
		dyn.when = f3.when;
		mk.when  = caps.mako_at_start || caps.mako_live ? When::Apply : When::NextStart;
		md.when  = mk.when;
		lf.when  = When::Apply; // (its own device and library: nothing asked for at start but the timeline semaphore, always)
		if (!fsr3) Off(f3, "no_hook");
		if (!fsr3) Off(dyn, "no_hook");
		// A profile that takes the dynamic mode only runs 2x as dynamic (nativeUpscaler.cpp SetFrameGen; G37, G47 C9)
		if (caps.fg_dynamic_only) Off(f3, "dynamic_only");
		if (!caps.mako_package) Off(mk, "missing:mako_package");
		if (pssr && caps.pssr_path && kyty && !s.mako_kyty) Off(mk, Code("not_with", RowKey::Source, "pssr"));
		// MAKO FG at the dynamic cadence (gaps.md G52): Kyty's runtime (which reads the profile's motion vectors), in a
		// build that has it.
		if (!caps.mako_dynamic) Off(md, "missing:mako_dynamic");
		if (!caps.mako_package) Off(md, "missing:mako_package");
		if (!fsr3) Off(md, "no_hook");
		if (!s.mako_kyty) Off(md, "not_with_mako_program");
		if (!caps.lsfg_missing.empty()) Off(lf, caps.lsfg_missing); // (LSFG also on the PSSR route: its guides carry the HUD-less frame)
		memory(f3, adds(s.upscaler, s.output, FrameGen::Fsr3, s.source));
		memory(dyn, adds(s.upscaler, s.output, FrameGen::Fsr3Dynamic, s.source));
		if (fsr3 && caps.profile_untested && f3.ok) f3.note = "untested"; // (the profile's guides, as the upscalers)
		memory(mk, adds(s.upscaler, s.output, FrameGen::Mako, s.source));
		memory(md, adds(s.upscaler, s.output, FrameGen::MakoDynamic, s.source));
		memory(lf, adds(s.upscaler, s.output, FrameGen::Lsfg, s.source));
	}

	// -- Output: 1800 / 1440 with a Kyty upscaler where the title takes them; 1080 with the game's own where checked
	//    (run script KYTY_MENU_OUTPUT_HLX / _GAME, nativeUpscaler.cpp TargetHeight; on the PSSR route its HLX output) --
	{
		auto& r    = p.Row(RowKey::Output);
		r.when     = When::NextStart;
		r.selected = std::max(OptionIndex(RowKey::Output, s.output == 0 ? "" : std::to_string(s.output)), 0);
		for (auto& o: r.options) o.when = When::NextStart;
		for (const int h: {1800, 1440}) {
			auto& o = Opt(r, RowKey::Output, std::to_string(h).c_str());
			if (!Has(caps.outputs_kyty, h)) Off(o, "no_hook");
			// HLX keeps 4K for an output below the render size (nativeUpscaler.cpp TargetHeight: hlx_output_kept; G47 B8)
			if (kyty && s.render_h > h) Off(o, "below_render");
			if (!kyty) Off(o, Code("not_with", RowKey::Upscaler, "game"));
			if (kyty) memory(o, adds(s.upscaler, h, s.framegen, s.source));
		}
		auto& o1080 = Opt(r, RowKey::Output, "1080");
		if (kyty) Off(o1080, Code("needs", RowKey::Upscaler, "game"));
		if (!Has(caps.outputs_game, 1080)) Off(o1080, caps.outputs_kyty.empty() && caps.outputs_game.empty() ? "no_hook" : "untested");
		bool any = s.output != 0;
		for (size_t i = 1; i < r.options.size(); i++) any = any || r.options[i].ok;
		r.visible = any || !caps.outputs_kyty.empty() || !caps.outputs_game.empty();
	}

	// -- Frame rate cap: every title, live (videoOut's flip rate override) --
	{
		auto& r    = p.Row(RowKey::FpsCap);
		r.visible  = true;
		r.when     = When::Live;
		r.selected = s.fps_cap < 0 ? 0 : 1 + std::min(s.fps_cap, 2);
	}

	// -- Advanced: the HLX DLSS backend (a helper with the Vulkan route), the upscaler memory fit (a profile) --
	{
		auto& r    = p.Row(RowKey::HlxBackend);
		r.visible  = caps.profile && caps.hlx_backend_row;
		r.when     = When::NextStart;
		r.selected = s.hlx_vulkan ? 1 : 0;
		for (auto& o: r.options) o.when = When::NextStart;
		auto& f    = p.Row(RowKey::Fit);
		f.visible  = caps.profile;
		f.when     = When::NextStart;
		f.selected = s.fit ? 1 : 0;
		for (auto& o: f.options) o.when = When::NextStart;
	}

	// -- Advanced, MAKO FG: with MAKO FG chosen (its default combination: Kyty's runtime, draw-ahead, HUD mask, pacing
	//    lead; makoRuntime.cpp, swapchain.cpp). Kyty's runtime needs the profile's motion vectors; the HUD mask needs it
	//    and a HUD-less frame. Next start (each is read once). --
	{
		const bool mako = s.framegen == FrameGen::Mako || s.framegen == FrameGen::MakoDynamic;
		const bool dyn  = s.framegen == FrameGen::MakoDynamic; // (draw-ahead and the pacing lead are 2x's pacing: not shown)
		const auto row  = [&](RowKey k, bool on) -> RowPlan& {
            auto& r    = p.Row(k);
            r.visible  = mako;
            r.when     = When::NextStart;
            r.selected = on ? 0 : 1;
            for (auto& o: r.options) o.when = When::NextStart;
            return r;
		};
		// The variant row (makoVariant.h): Kyty's runtime on FSR 3 optical flow or on the title's motion vectors (both need
		// the profile's guides: depth orders surfaces with either), or MAKO FG's own program where it is on this PC.
		auto& va    = row(RowKey::MakoVariant, true);
		va.selected = !s.mako_kyty ? 2 : s.mako_flow ? 0 : 1;
		if (!(caps.profile && caps.fg_guides)) {
			Off(Opt(va, RowKey::MakoVariant, "flow"), "no_hook");
			Off(Opt(va, RowKey::MakoVariant, "game"), "no_hook");
		}
		auto& prog = Opt(va, RowKey::MakoVariant, "program");
		if (pssr && caps.pssr_path && kyty) Off(prog, Code("not_with", RowKey::Source, "pssr"));
		if (dyn) Off(prog, Code("not_with", RowKey::FrameGen, "mako_dynamic"));
		if (!caps.mako_program) Off(prog, "missing:mako_program");
		// During play (the presenter makes a new generator: makoVariant.h). The program shares a semaphore the device asks
		// for at start only (vulkanWindow.cpp): during play where MAKO FG was chosen at start, else from the next start.
		va.when                                  = When::Apply;
		Opt(va, RowKey::MakoVariant, "flow").when = When::Apply;
		Opt(va, RowKey::MakoVariant, "game").when = When::Apply;
		prog.when                                = caps.mako_at_start ? When::Apply : When::NextStart;
		row(RowKey::MakoDrawAhead, s.mako_draw_ahead).visible = mako && !dyn;
		auto& hud = row(RowKey::MakoHudMask, s.mako_hud_mask);
		if (!s.mako_kyty) Off(Opt(hud, RowKey::MakoHudMask, "1"), "not_with_mako_program");
		if (!caps.hudless) Off(Opt(hud, RowKey::MakoHudMask, "1"), "no_hook");
		row(RowKey::MakoPaceLead, s.mako_pace_lead).visible = mako && !dyn;
	}

	// -- Advanced, Pro console mode (KYTYPS5_TRINITY, the run script's --trinity; next start): shown on every title, greyed
	//    with its reason until Pro mode starts a game on the native path (gaps.md G28; ISSUES.md "native PSSR"). The env
	//    file sets it; a menu-file line is not read by the run script. --
	{
		auto& r    = p.Row(RowKey::ProMode);
		r.visible  = true;
		r.when     = When::NextStart;
		r.selected = s.pro_mode ? 1 : 0;
		for (auto& o: r.options) o.when = When::NextStart;
		if (!caps.pro_mode_ok) {
			Off(Opt(r, RowKey::ProMode, "1"), "pro_unchecked");
			if ((s.env_set & (1u << static_cast<unsigned>(RowKey::ProMode))) == 0) r.reason = "pro_unchecked";
		}
	}

	// A row the env file sets: greyed, the env file wins at every start.
	for (int k = 0; k < kRowCount; k++) {
		if ((s.env_set & (1u << static_cast<unsigned>(k))) != 0 && p.rows[static_cast<size_t>(k)].reason.empty()) {
			p.rows[static_cast<size_t>(k)].reason = "set_by_env";
		}
	}
	(void)disp; // (no option depends on SDR / HDR today: the run script's HDR fallback only drops a title default)
	return p;
}

// ---- text ----
std::vector<Fallback> ParseFallbacks(const char* v) {
	std::vector<Fallback> out;
	const std::string     all = v != nullptr ? v : "";
	size_t                at  = 0;
	while (at < all.size() && out.size() < kMaxFallbacks) {
		size_t end = all.find(';', at);
		if (end == std::string::npos) end = all.size();
		const std::string e = all.substr(at, end - at);
		at                  = end + 1;
		std::string f[4];
		size_t      n = 0, p = 0;
		for (; n < 4; n++) {
			const size_t q = e.find('|', p);
			f[n]           = e.substr(p, q == std::string::npos ? std::string::npos : q - p);
			if (q == std::string::npos) break;
			p = q + 1;
		}
		if (n != 3 || f[0].empty() || f[1].empty() || f[2].empty() || f[0].size() > 32 || e.size() > 400) continue; // (exactly 4 fields)
		out.push_back({f[0], f[1], f[2], f[3], "start"});
	}
	return out;
}

namespace {
std::mutex            g_fb_mutex;
std::vector<Fallback> g_fb;       // (g_fb_mutex) at most kMaxFallbacks
unsigned              g_fb_rev = 0; // (g_fb_mutex)
} // namespace
void ReportFallback(const std::string& row, const std::string& asked, const std::string& running, const std::string& why) {
	Fallback f {row, asked, running, why, "kyty"};
	{
		std::scoped_lock lock(g_fb_mutex);
		auto             it = std::find_if(g_fb.begin(), g_fb.end(), [&](const Fallback& x) { return x.row == row; });
		if (it != g_fb.end()) {
			if (it->asked == asked && it->running == running && it->why == why) return; // (no news: no line, no notice)
			g_fb.erase(it);
		}
		if (g_fb.size() >= kMaxFallbacks) g_fb.erase(g_fb.begin());
		g_fb.push_back(f);
		g_fb_rev++;
	}
	std::fprintf(stderr, "[image] fallback %s: %s\n", row.c_str(), FallbackText(f).c_str());
}
void ClearFallback(const std::string& row) {
	std::scoped_lock lock(g_fb_mutex);
	auto             it = std::find_if(g_fb.begin(), g_fb.end(), [&](const Fallback& x) { return x.row == row; });
	if (it == g_fb.end()) return;
	g_fb.erase(it);
	g_fb_rev++;
	std::fprintf(stderr, "[image] fallback %s: runs as asked again\n", row.c_str());
}
std::vector<Fallback> Fallbacks() {
	std::scoped_lock lock(g_fb_mutex);
	return g_fb;
}
unsigned FallbackRevision() {
	std::scoped_lock lock(g_fb_mutex);
	return g_fb_rev;
}
std::vector<Fallback> MergeFallbacks(const std::vector<Fallback>& start, const std::vector<Fallback>& kyty) {
	std::vector<Fallback> out;
	for (const auto& f: start) {
		const bool newer = std::any_of(kyty.begin(), kyty.end(), [&](const Fallback& k) { return k.row == f.row; });
		if (!newer && out.size() < kMaxFallbacks) out.push_back(f);
	}
	for (const auto& f: kyty) {
		if (out.size() < kMaxFallbacks) out.push_back(f);
	}
	return out;
}
std::string FallbackText(const Fallback& f) {
	return "asked " + f.asked + ", running " + f.running + (f.why.empty() ? std::string() : ": " + f.why);
}
bool FallbackLasting(const Fallback& f) {
	return f.running != "paused";
}
RowKey FallbackRow(const std::string& row) {
	if (row == "upscaler") return RowKey::Upscaler;
	if (row == "framegen" || row == "framegen_cadence") return RowKey::FrameGen;
	if (row == "source") return RowKey::Source;
	if (row == "render") return RowKey::Render;
	if (row == "output") return RowKey::Output;
	if (row == "hlx_backend") return RowKey::HlxBackend;
	return RowKey::Count;
}
std::pair<bool, std::string> FallbackRunningValue(const Fallback& f) {
	const auto starts = [&f](const char* p) { return f.running.rfind(p, 0) == 0; };
	switch (FallbackRow(f.row)) {
		case RowKey::Source: return starts("Standard") ? std::pair<bool, std::string> {true, "standard"} : std::pair<bool, std::string> {};
		case RowKey::Output: return starts("4K") ? std::pair<bool, std::string> {true, ""} : std::pair<bool, std::string> {};
		case RowKey::HlxBackend: return starts("D3D12") ? std::pair<bool, std::string> {true, "d3d12"} : std::pair<bool, std::string> {};
		case RowKey::FrameGen:
			if (f.running == "Off") return {true, "off"};
			if (f.row == "framegen_cadence") return {true, "fsr3_dynamic"};
			return {};
		case RowKey::Render: {
			if (starts("the game's own size")) return {true, "game"};
			char*      end = nullptr;
			const long h   = std::strtol(f.running.c_str(), &end, 10);
			if (h >= 144 && h <= 4320 && end != nullptr && *end == 'p') return {true, "fixed:" + std::to_string(h)};
			return {};
		}
		default: return {};
	}
}

std::string StatusLine(const Plan& plan, const TitleCaps& caps, const ImageSettings& s, const DisplayState& disp) {
	std::string line = "Renders ";
	const bool  drs  = caps.backend == Backend::Table || caps.backend == Backend::Step || caps.backend == Backend::Bounds;
	const int   h    = s.render_h > 0 ? s.render_h : caps.ps5_h;
	if (h > 0) {
		line += (drs ? "up to " : "") + std::to_string(h) + "p";
		if (caps.ps5_h > 0 && h == caps.ps5_h) {
			line += " (PS5)";
		} else if (caps.ps5_h > 0) {
			line += " (" + std::to_string(static_cast<int>(std::lround(100.0 * h / caps.ps5_h))) + " %)";
		}
	} else if (s.render.kind == RenderResolution::Kind::Scale && caps.backend != Backend::None) {
		// Scale before its base size is known (Ghost of Yotei: the mode's best size, found by a probe): the game's size
		// renders until then, and the line says which choice waits (gaps.md G42)
		line += "the game's size (Scale " + std::to_string(s.render.value) + " % once the mode's best size is known)";
	} else {
		line += "the game's size";
	}
	const bool pssr_only = caps.pssr_path && !caps.profile;
	const bool kyty      = (caps.profile || pssr_only) && s.upscaler != Upscaler::Game;
	const bool pssr_refused = std::any_of(plan.fallbacks.begin(), plan.fallbacks.end(), [](const Fallback& f) { return f.row == "source"; });
	if (kyty && (s.source == Source::Pssr || pssr_only) && caps.pssr_path && !pssr_refused) line += " \xc2\xb7 PSSR"; // (refused: its fallback says so)
	line += std::string(" \xe2\x86\x92 ") + (caps.profile || pssr_only ? OptionLabel(RowKey::Upscaler, static_cast<int>(s.upscaler)) : "the game's upscaler");
	line += " \xe2\x86\x92 " + std::to_string(plan.output_h) + "p";
	line += std::string(" \xc2\xb7 FG ") + (s.framegen == FrameGen::Off ? "off" : OptionLabel(RowKey::FrameGen, static_cast<int>(s.framegen)));
	if (s.fps_cap < 0) {
		line += " \xc2\xb7 cap: game";
	} else if (disp.refresh_hz > 0) {
		line += " \xc2\xb7 cap " + std::to_string(disp.refresh_hz / (s.fps_cap + 1));
	} else { // (the refresh rate not known: the catalog's words)
		line += std::string(" \xc2\xb7 cap: ") + OptionLabel(RowKey::FpsCap, 1 + std::min(s.fps_cap, 2));
	}
	// What does not run as asked (G47): the first two, then a count
	for (size_t i = 0; i < plan.fallbacks.size() && i < 2; i++) line += " \xc2\xb7 " + FallbackText(plan.fallbacks[i]);
	if (plan.fallbacks.size() > 2) line += " \xc2\xb7 +" + std::to_string(plan.fallbacks.size() - 2) + " more";
	return line;
}

std::string MemoryLine(const Plan& now, const Plan* staged) {
	std::string parts;
	const auto  part = [&parts](const char* what, int mib) {
        if (mib > 0) parts += (parts.empty() ? "" : " \xc2\xb7 ") + std::string(what) + " +" + std::to_string(mib) + " MiB";
	};
	part("upscaler", now.upscaler_mib);
	part("FG", now.framegen_mib);
	part("PSSR", now.source_mib);
	if (parts.empty()) parts = "Kyty adds nothing";
	if (now.mib_partial) parts += " (a part not measured)";
	std::string line = "Memory ";
	if (now.budget_mib > 0) {
		constexpr int kCells = 16;
		const int     used   = std::clamp(static_cast<int>(std::lround(static_cast<double>(now.kyty_mib) * kCells / now.budget_mib)), 0, kCells);
		for (int i = 0; i < kCells; i++) line += i < used ? "\xe2\x96\x88" : "\xe2\x96\x91"; // full / light shade
		line += " " + parts + " \xc2\xb7 ";
		line += now.kyty_mib <= now.budget_mib ? std::to_string(now.budget_mib - now.kyty_mib) + " MiB left in this game's budget"
		                                       : std::to_string(now.kyty_mib - now.budget_mib) + " MiB over this game's budget";
	} else {
		line += parts + " \xc2\xb7 this game's budget is not measured";
	}
	if (staged != nullptr && staged->kyty_mib != now.kyty_mib) {
		const int d = staged->kyty_mib - now.kyty_mib;
		line += " \xc2\xb7 staged " + std::string(d >= 0 ? "+" : "\xe2\x88\x92") + std::to_string(std::abs(d)) + " MiB";
	}
	return line;
}

namespace {
std::string Json(const std::string& s) {
	std::string o = "\"";
	for (const char ch: s) {
		const auto c = static_cast<unsigned char>(ch);
		if (ch == '"' || ch == '\\') {
			o += '\\';
			o += ch;
		} else if (c < 0x20) {
			char b[8];
			std::snprintf(b, sizeof(b), "\\u%04x", c);
			o += b;
		} else {
			o += ch;
		}
	}
	return o + "\"";
}
const char* BackendName(Backend b) {
	static constexpr const char* kNames[] = {"", "live", "table", "step", "mode", "bounds", "tier"};
	return kNames[static_cast<int>(b)];
}
} // namespace

std::string PlanJson(const Plan& plan, const TitleCaps& caps, const ImageSettings& s, const DisplayState& disp, long long written) {
	std::string j = "{\"schema\": \"kyty-image-plan\", \"version\": 1, \"title\": " + Json(caps.title_id) +
	                ", \"written\": " + std::to_string(written) + ", \"hdr\": " + (disp.hdr ? "true" : "false") +
	                ", \"backend\": " + Json(BackendName(caps.backend)) + ", \"status\": " + Json(StatusLine(plan, caps, s, disp)) +
	                ", \"memory\": {\"line\": " + Json(MemoryLine(plan, nullptr)) + ", \"kyty_mib\": " + std::to_string(plan.kyty_mib) +
	                ", \"upscaler_mib\": " + std::to_string(plan.upscaler_mib) + ", \"framegen_mib\": " + std::to_string(plan.framegen_mib) +
	                ", \"source_mib\": " + std::to_string(plan.source_mib) + ", \"partial\": " + (plan.mib_partial ? "true" : "false") +
	                ", \"budget_mib\": " + (plan.budget_mib >= 0 ? std::to_string(plan.budget_mib) : std::string("null")) + "}, \"rows\": [";
	for (int k = 0; k < kRowCount; k++) {
		const auto  rk = static_cast<RowKey>(k);
		const auto& r  = plan.rows[static_cast<size_t>(k)];
		j += std::string(k == 0 ? "" : ", ") + "{\"key\": " + Json(RowName(rk)) + ", \"visible\": " + (r.visible ? "true" : "false") +
		     ", \"when\": " + Json(WhenKey(r.when)) + ", \"selected\": " +
		     (r.selected >= 0 && r.selected < OptionCount(rk) ? Json(OptionValue(rk, r.selected)) : std::string("null")) +
		     ", \"reason\": " + Json(r.reason) + ", \"options\": [";
		for (size_t i = 0; i < r.options.size(); i++) {
			const auto& o = r.options[i];
			j += std::string(i == 0 ? "" : ", ") + "{\"value\": " + Json(OptionValue(rk, static_cast<int>(i))) + ", \"ok\": " +
			     (o.ok ? "true" : "false") + ", \"reason\": " + Json(o.reason) + ", \"hint\": " + Json(o.ok ? "" : ReasonText(o.reason)) +
			     ", \"note\": " + Json(o.note) + ", \"note_text\": " + Json(o.note.empty() ? "" : ReasonText(o.note)) +
			     ", \"mib\": " + (o.mib >= 0 ? std::to_string(o.mib) : std::string("null")) + ", \"when\": " + Json(WhenKey(o.when)) + "}";
		}
		j += "], \"values\": [";
		for (size_t i = 0; i < r.values.size() && i < 32; i++) {
			j += std::string(i == 0 ? "" : ", ") + "{\"value\": " + Json(r.values[i].value) + ", \"label\": " + Json(r.values[i].label) + "}";
		}
		j += "]}";
	}
	j += "], \"fallbacks\": [";
	for (size_t i = 0; i < plan.fallbacks.size() && i < kMaxFallbacks; i++) {
		const auto& f = plan.fallbacks[i];
		j += std::string(i == 0 ? "" : ", ") + "{\"row\": " + Json(f.row) + ", \"asked\": " + Json(f.asked) + ", \"running\": " +
		     Json(f.running) + ", \"why\": " + Json(f.why) + ", \"source\": " + Json(f.source) + ", \"text\": " + Json(FallbackText(f)) + "}";
	}
	return j + "]}\n";
}

} // namespace ImagePipeline
