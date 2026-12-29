// The image pipeline's catalog and resolver (graphics/picture/control/imageOptions.h, beta/image-options.json): the
// generated header against the JSON, one block per title of image-pipeline-design.md section 8, agreement with the
// engine's own predicates where they are callable here (loader/pssrUnlock.h, loader/renderResolution.h), the memory
// table, the menu-file migration.
#include "graphics/picture/control/fallbackStore.h"
#include "graphics/picture/control/imageOptions.h"
#include "graphics/picture/control/imageOptionsCatalog.h"
#include "graphics/picture/control/menuFile.h"
#include "graphics/picture/control/optionCosts.h"
#include "graphics/picture/control/planFile.h"
#include "graphics/picture/control/statusLine.h"
#include "loader/pssrUnlockFile.h"
#include "loader/renderResolution.h"
#include "graphics/presentation/makoModel.h"
#include "graphics/picture/control/makoVariant.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

namespace {
int g_failed = 0;
void Check(bool condition, const char* text, int line) {
	if (!condition) {
		std::fprintf(stderr, "ImagePipelineTests:%d: %s\n", line, text);
		g_failed++;
	}
}
#define CHECK(x) Check((x), #x, __LINE__)

using namespace Picture::Control;
namespace RR = RenderResolution;

bool Eq(const char* a, const std::string& b) {
	return a != nullptr && b == a;
}
bool Str(const char* a, const nlohmann::json& j) { // a nullable string against a JSON string or null
	return j.is_null() ? a == nullptr : j.is_string() && Eq(a, j.get<std::string>());
}

bool& MakoPackage(TitleCaps& c) { // MAKO FG's program or model is on this PC
	return c.files_there[static_cast<size_t>(Picture::FrameGen::Maker::Mako)];
}
const OptionState& O(const Plan& p, RowKey k, const char* value) {
	static const OptionState none {.ok = false, .reason = "absent", .note = {}};
	const int i = OptionIndex(k, value);
	return i < 0 ? none : p.Row(k).options[static_cast<size_t>(i)];
}
bool Ok(const Plan& p, RowKey k, const char* value) {
	return O(p, k, value).ok;
}
std::string Why(const Plan& p, RowKey k, const char* value) {
	return O(p, k, value).reason;
}
bool Shown(const Plan& p, RowKey k) {
	return p.Row(k).visible;
}

// ---- the titles of the design's capability matrix, as Kyty finds them at start ----
TitleCaps Ppsa38500() {
	TitleCaps c;
	c.title_id        = "PPSA38500";
	c.backend         = Backend::Live;
	c.backend_live    = true;
	c.profile         = true;
	c.despeckle_route = true;
	c.outputs_kyty    = {1800, 1440, 1080};
	c.pssr_path       = Loader::PssrUnlock::Find("PPSA38500", "01.002.001") != nullptr;
	c.fg_guides       = true;
	c.hudless         = true;
	c.hlx_backend_row = true;
	c.ps5_h           = 1440;
	c.framegen_mib    = {0, 522, 549, 492, 519}; // (by mode; the running game's: NativeUpscaler::FrameGenCostMiB)
	return c;
}
TitleCaps Des() {
	TitleCaps c;
	c.title_id        = "PPSA01341";
	c.backend         = Backend::Mode;
	c.profile         = true;
	c.despeckle_route = true;
	c.outputs_kyty    = {1440};
	c.pssr_path       = Loader::PssrUnlock::Find("PPSA01341", "01.007.000") != nullptr;
	c.ps5_h           = 1440;
	return c;
}
TitleCaps Yotei() {
	TitleCaps c;
	c.title_id     = "PPSA26344";
	c.backend      = Backend::Table;
	c.backend_live = true;
	c.ps5_h        = 2160;
	return c;
}
TitleCaps Wolverine() {
	TitleCaps c;
	c.title_id     = "PPSA03671";
	c.backend      = Backend::Step;
	c.backend_live = true;
	c.profile      = true;
	c.outputs_kyty = {1440};
	c.ps5_h        = 1440;
	return c;
}
TitleCaps Astro() {
	TitleCaps c;
	c.title_id = "PPSA21564";
	c.backend  = Backend::Tier;
	c.profile  = true;
	c.hudless  = true;
	c.ps5_h    = 1872;
	return c;
}
TitleCaps Saros() {
	TitleCaps c;
	c.title_id     = "PPSA07631";
	c.backend      = Backend::Bounds;
	c.backend_live = true;
	c.ps5_h        = 1440;
	return c;
}
TitleCaps Gt7() {
	TitleCaps c;
	c.title_id = "PPSA01317";
	c.backend  = Backend::Mode;
	return c;
}
TitleCaps Plain() {
	TitleCaps c;
	c.title_id = "PPSA99999";
	return c;
}

Plan R(const TitleCaps& c, const ImageSettings& s, int budget = -1, bool hdr = false) {
	const Sizes at {s.render_h > 0 ? s.render_h : 2160, 2160};
	return Resolve(c, s, DisplayState {hdr, 60}, MemBudget {.budget_mib = budget, .now = at, .staged = at});
}

void CatalogMatchesJson() {
	std::ifstream in(KYTY_IMAGE_OPTIONS_JSON);
	CHECK(in.good());
	if (!in.good()) return;
	const auto j = nlohmann::json::parse(in, nullptr, false);
	CHECK(!j.is_discarded());
	if (j.is_discarded()) return;
	namespace C = Catalog;
	CHECK(j["rows"].size() == std::size(C::kRows));
	for (size_t i = 0; i < std::size(C::kRows) && i < j["rows"].size(); i++) {
		const auto& r = j["rows"][i];
		const auto& h = C::kRows[i];
		CHECK(Str(h.key, r["key"]));
		CHECK(Str(h.label, r["label"]));
		CHECK(Str(h.alt_label, r.value("alt_label", nlohmann::json())));
		CHECK(Str(h.group, r["group"]));
		CHECK(Str(h.menu_key, r["menu_key"]));
		CHECK(Str(h.description, r["description"]));
		CHECK(static_cast<size_t>(h.option_count) == r["options"].size());
		for (int o = 0; o < h.option_count && static_cast<size_t>(o) < r["options"].size(); o++) {
			const auto& jo = r["options"][static_cast<size_t>(o)];
			CHECK(Str(h.options[o].key, jo["key"]));
			CHECK(Str(h.options[o].value, jo["value"]));
			CHECK(Str(h.options[o].label, jo["label"]));
			CHECK(Str(h.options[o].description, jo["description"]));
			CHECK(Str(h.options[o].missing, jo.value("missing", "")));
			CHECK(*h.options[o].missing == '\0' || ReasonText(h.options[o].missing) != h.options[o].missing); // (a code that has a text)
		}
	}
	CHECK(j["groups"].size() == std::size(C::kGroups));
	CHECK(j["reasons"].size() == std::size(C::kReasons));
	for (size_t i = 0; i < std::size(C::kReasons) && i < j["reasons"].size(); i++) {
		CHECK(Str(C::kReasons[i].key, j["reasons"][i]["code"]));
		CHECK(Str(C::kReasons[i].text, j["reasons"][i]["text"]));
	}
	CHECK(j["memory"]["upscaler"].size() == std::size(C::kUpscalerMiB));
	for (size_t i = 0; i < std::size(C::kUpscalerMiB) && i < j["memory"]["upscaler"].size(); i++) {
		const auto& m = j["memory"]["upscaler"][i];
		CHECK(Str(C::kUpscalerMiB[i].option, m["option"]));
		CHECK(C::kUpscalerMiB[i].render == m["render"].get<int>() && C::kUpscalerMiB[i].output == m["output"].get<int>() &&
		      C::kUpscalerMiB[i].mib == m["mib"].get<int>());
	}
	CHECK(j["memory"]["upscaler_as"].size() == std::size(C::kUpscalerMiBAs));
	for (size_t i = 0; i < std::size(C::kUpscalerMiBAs) && i < j["memory"]["upscaler_as"].size(); i++) {
		CHECK(Str(C::kUpscalerMiBAs[i].option, j["memory"]["upscaler_as"][i]["option"]) && Str(C::kUpscalerMiBAs[i].as, j["memory"]["upscaler_as"][i]["as"]));
	}
	for (int u = 1; u < static_cast<int>(UpscalerKind::Count); u++) { // whether it fits can be asked of every one, at every size
		for (const int out: {1080, 1440, 1800, 2160}) CHECK(UpscalerNeedMiB(static_cast<UpscalerKind>(u), 1080, out, true) > 0);
	}
	CHECK(C::kPssrMiB == j["memory"]["pssr"].get<int>());
	CHECK(j["costs"].size() == std::size(C::kCosts));
	CHECK(j["titles"].size() == std::size(C::kTitles));
	CHECK(j["preset_heights"].size() == std::size(C::kPresetHeights));
	// The resolver's rows are the catalog's, in its order; every option value of the upscaler row is one the engine reads.
	const char* names[] = {"render", "render_value", "lowest", "upscaler", "source", "sharpen", "despeckle", "framegen",
	                       "output", "fps_cap", "hlx_backend", "mako_variant", "real_draw_ahead", "mako_hud_mask",
	                       "real_pace_lead", "pro_mode"};
	CHECK(std::size(names) == static_cast<size_t>(kRowCount));
	for (int k = 0; k < kRowCount; k++) CHECK(std::strcmp(RowName(static_cast<RowKey>(k)), names[k]) == 0);
	for (int u = 0; u < static_cast<int>(UpscalerKind::Count); u++) {
		CHECK(std::strcmp(OptionValue(RowKey::Upscaler, u), UpscalerKey(static_cast<UpscalerKind>(u))) == 0);
	}
	// Decided labels (image-pipeline-design.md section 5).
	CHECK(Eq(RowLabel(RowKey::Render), "Render resolution"));
	CHECK(Eq(OptionLabel(RowKey::Upscaler, 0), "Game's own") && Eq(OptionLabel(RowKey::Upscaler, 1), "FSR 3.1.4 (Kyty)") &&
	      Eq(OptionLabel(RowKey::Upscaler, 2), "QSSR (Native ML)") && Eq(OptionLabel(RowKey::Upscaler, 3), "HLX FSR 4.1.2 Lite") &&
	      Eq(OptionLabel(RowKey::Upscaler, 4), "HLX FSR 4.1.2 Full") && Eq(OptionLabel(RowKey::Upscaler, 5), "HLX DLSS (Model E)"));
	CHECK(Eq(OptionLabel(RowKey::Source, 1), "PSSR (as on PS5 Pro)"));
	CHECK(Eq(OptionLabel(RowKey::FrameGen, 1), "FSR 3.1.4 FG (2x)") && Eq(OptionLabel(RowKey::FrameGen, 2), "FSR 3.1.4 FG (dynamic 60)") &&
	      Eq(OptionLabel(RowKey::FrameGen, 3), "MAKO FG (2x)"));
	CHECK(std::strstr(OptionDescription(RowKey::FrameGen, 2), "up to 60 frames") != nullptr);
	CHECK(std::strstr(OptionDescription(RowKey::FrameGen, 3), "MAKO FG by Eugenio Segala") != nullptr);
	CHECK(std::strstr(OptionDescription(RowKey::FrameGen, 3), "https://creativecommons.org/licenses/by-nc/4.0/") != nullptr);
	CHECK(OptionCount(RowKey::Sharpen) == 12 && Eq(OptionLabel(RowKey::Sharpen, 0), "Game") && Eq(OptionLabel(RowKey::Sharpen, 1), "Off"));
	CHECK(Eq(OptionLabel(RowKey::Despeckle, 2), "Specks and glints"));
}

void Ppsa38500Block() {
	const TitleCaps c = Ppsa38500();
	CHECK(c.pssr_path); // pssrUnlock.h knows this executable
	ImageSettings s;
	s.render   = {RR::Kind::Scale, 75};
	s.render_h = 1080;
	s.upscaler = UpscalerKind::Hlx;
	Plan p     = R(c, s);
	// Rows in frame order, all shown with a Kyty upscaler on the PSSR-capable title.
	for (RowKey k: {RowKey::Render, RowKey::RenderValue, RowKey::Upscaler, RowKey::Source, RowKey::Sharpen, RowKey::Despeckle,
	                RowKey::FrameGen, RowKey::Output, RowKey::FpsCap, RowKey::HlxBackend}) {
		CHECK(Shown(p, k));
	}
	CHECK(!Shown(p, RowKey::Lowest));     // no DRS bounds
	CHECK(!Shown(p, RowKey::MakoVariant)); // MAKO FG not chosen
	CHECK(p.Row(RowKey::Render).when == When::Apply);
	CHECK(p.Row(RowKey::Source).when == When::NextStart);
	CHECK(Ok(p, RowKey::Source, "pssr"));
	CHECK(Ok(p, RowKey::Output, "1800") && Ok(p, RowKey::Output, "1440"));
	CHECK(Ok(p, RowKey::Output, "1080"));
	{ // rendered larger than it
		ImageSettings larger = s;
		larger.render_h      = 1440;
		CHECK(ReasonText(Why(R(c, larger), RowKey::Output, "1080")) == "Smaller than Render resolution: lower that first");
	}
	{ // the row's options below 4K are the sizes the emulator knows
		size_t reduced = 0;
		for (int i = 0; i < OptionCount(RowKey::Output); i++) {
			const int h = std::atoi(OptionValue(RowKey::Output, i));
			CHECK(RenderResolution::ReducedOutput(h) == h);
			reduced += h != 0 ? 1 : 0;
		}
		CHECK(reduced == std::size(RenderResolution::kReducedOutputs));
	}
	// The Upscale to row runs from the lowest size to the screen's (2026-12-22, as Scale does); next start, and live
	// where the engine takes the target itself (Capabilities::output_live).
	CHECK(OptionIndex(RowKey::Output, "1080") == 0 && OptionIndex(RowKey::Output, "1440") == 1 && OptionIndex(RowKey::Output, "1800") == 2 &&
	      OptionIndex(RowKey::Output, "") == 3);
	CHECK(p.Row(RowKey::Output).when == When::NextStart && p.Row(RowKey::Output).selected == OptionIndex(RowKey::Output, ""));
	{
		TitleCaps live   = c;
		live.output_live  = true;
		CHECK(R(live, s).Row(RowKey::Output).when == When::Live && R(live, s).Row(RowKey::Output).options[1].when == When::Live);
		ImageSettings on = s;
		on.output        = 1080;
		CHECK(Ok(R(live, on), RowKey::Output, "1080") && R(live, on).output_h == 1080);
		on.output = 0;
		CHECK(R(live, on).output_h == 2160);
		on.output = 1800;
		CHECK(R(live, on).output_h == 1800);
	}
	// PSSR chosen: the game's upscaler greyed naming the source row; render next start; the route takes 1800 / 1440
	// (2026-12-20: HLX's output at that size, stretched into the title's output). FSR 3 FG
	// (fixed 2x) goes with it since 574b4c013 (pssr-fsr3fg).
	s.source = Source::Pssr;
	p        = R(c, s);
	CHECK(Ok(p, RowKey::FrameGen, "fsr3"));
	CHECK(ReasonText("not_with:source=pssr") == "Doesn't work with Image source: PSSR (as on PS5 Pro)");
	CHECK(Ok(p, RowKey::Output, "1440") && Ok(p, RowKey::Output, "1800"));
	CHECK(Why(p, RowKey::Upscaler, "game") == "not_with:source=pssr");
	CHECK(Ok(p, RowKey::FrameGen, "off"));
	CHECK(p.Row(RowKey::Render).when == When::NextStart); // pssrUnlockInstall.h: the scale is written before guest entry
	{ // KYTY_PSSR_LIVE (on by default): the live render scale runs on the PSSR path, so the row applies during play
		TitleCaps live = c;
		live.pssr_live = true;
		CHECK(R(live, s).Row(RowKey::Render).when == When::Apply);
	}
	CHECK(p.source_mib == Catalog::kPssrMiB);
	// MAKO FG with Kyty's runtime goes with PSSR (pssrUnlockInstall.h); with the program it does not.
	s.framegen     = FrameGenMode::Mako;
	TitleCaps cm   = c;
	MakoPackage(cm) = true;
	p               = R(cm, s);
	CHECK(Ok(p, RowKey::FrameGen, "mako"));
	CHECK(Shown(p, RowKey::MakoVariant) && Shown(p, RowKey::MakoHudMask) && Shown(p, RowKey::RealDrawAhead) && Shown(p, RowKey::RealPaceLead));
	for (const auto mode: {FrameGenMode::Off, FrameGenMode::Fsr3, FrameGenMode::Fsr3Dynamic, FrameGenMode::Mako, FrameGenMode::MakoDynamic}) { // (whoever makes the frames of 2x)
		ImageSettings t = s;
		t.framegen      = mode;
		const bool two  = mode == FrameGenMode::Fsr3 || mode == FrameGenMode::Mako;
		CHECK(Shown(R(cm, t), RowKey::RealDrawAhead) == two && Shown(R(cm, t), RowKey::RealPaceLead) == two);
	}
	CHECK(p.Row(RowKey::MakoVariant).selected == 0); // Kyty on FSR 3 optical flow by default
	CHECK(OptionCount(RowKey::MakoVariant) == 3 && std::strcmp(OptionValue(RowKey::MakoVariant, 0), "flow") == 0 &&
	      std::strcmp(OptionValue(RowKey::MakoVariant, 1), "game") == 0 && std::strcmp(OptionValue(RowKey::MakoVariant, 2), "program") == 0);
	CHECK(Ok(p, RowKey::MakoVariant, "flow") && Ok(p, RowKey::MakoVariant, "game"));
	s.mako_flow = false;
	CHECK(R(cm, s).Row(RowKey::MakoVariant).selected == 1);
	s.mako_flow = true;
	CHECK(Why(p, RowKey::MakoVariant, "program") == "not_with:source=pssr");
	{ // MAKO FG's own program is offered only when it is on this PC (KYTY_MAKO_FG_HOST, or the Decky download)
		ImageSettings t = s;
		t.source        = Source::Standard;
		CHECK(Why(R(cm, t), RowKey::MakoVariant, "program") == "missing:mako_program");
		TitleCaps ch   = cm;
		ch.mako_program = true;
		CHECK(Ok(R(ch, t), RowKey::MakoVariant, "program"));
		// The Kyty variants change during play; the program where MAKO FG was chosen at start (its device semaphore)
		CHECK(R(ch, t).Row(RowKey::MakoVariant).options[0].when == When::Apply && R(ch, t).Row(RowKey::MakoVariant).options[1].when == When::Apply);
		CHECK(R(ch, t).Row(RowKey::MakoVariant).options[2].when == When::NextStart);
		ch.mako_at_start = true;
		CHECK(R(ch, t).Row(RowKey::MakoVariant).options[2].when == When::Apply);
		CHECK(ReasonText("missing:mako_program") == "Not downloaded yet, 22 MB");
	}
	CHECK(Ok(p, RowKey::Source, "pssr"));
	s.mako_kyty = false;
	p           = R(cm, s);
	CHECK(Why(p, RowKey::Source, "pssr") == "not_with_mako_program" && Why(p, RowKey::FrameGen, "mako") == "not_with_mako_program"); // (Kyty's variants go with it)
	CHECK(Why(p, RowKey::MakoHudMask, "1") == "not_with_mako_program");
	CHECK(p.Row(RowKey::MakoVariant).selected == 2 && ReasonText("not_with_mako_program") == "Doesn't work with MAKO FG variant: Original MAKO FG program");
	// FSR 3 FG goes with PSSR (HLX FSR 4 and FSR 3.1), at any cadence (fixed, dynamic, automatic); an output size
	// blocks PSSR.
	s           = ImageSettings {};
	s.upscaler  = UpscalerKind::Fsr3;
	s.framegen  = FrameGenMode::Fsr3;
	p           = R(c, s);
	CHECK(Ok(p, RowKey::Source, "pssr"));
	s.upscaler = UpscalerKind::Hlx;
	CHECK(Ok(R(c, s), RowKey::Source, "pssr"));
	s.source = Source::Pssr;
	CHECK(Ok(R(c, s), RowKey::FrameGen, "fsr3")); // (choosing FSR 3.1.4 FG (2x) writes fsr3: fixed)
	s.source   = Source::Standard;
	s.upscaler = UpscalerKind::Fsr3;
	s.framegen = FrameGenMode::Off;
	s.output   = 1440;
	p          = R(c, s);
	CHECK(Ok(p, RowKey::Source, "pssr")); // (Upscale to 1440p: the route's HLX output)
	s.output = 1080;
	CHECK(Ok(R(c, s), RowKey::Source, "pssr") && R(c, s).output_h == 1080);
	s.output = 1440;
	p        = R(c, s);
	CHECK(p.output_h == 1440);
	// The game's upscaler: Image source shown on Standard with PSSR greyed; no despeckle; the outputs below 4K greyed.
	s        = ImageSettings {};
	p        = R(c, s);
	CHECK(Shown(p, RowKey::Source) && p.Row(RowKey::Source).selected == 0);
	CHECK(Ok(p, RowKey::Source, "standard") && Why(p, RowKey::Source, "pssr") == "not_with:upscaler=game");
	s.source = Source::Pssr; // (a line left from a Kyty upscaler: still Standard with the game's own)
	CHECK(R(c, s).Row(RowKey::Source).selected == 0);
	s.source = Source::Standard;
	CHECK(!Shown(p, RowKey::Despeckle));
	CHECK(Why(p, RowKey::Output, "1080") == "not_with:upscaler=game");
	CHECK(Why(p, RowKey::Output, "1800") == "not_with:upscaler=game");
	CHECK(p.kyty_mib == 0);
	// FSR 3 needs no package; MAKO FG without the package is greyed with its own reason.
	CHECK(Ok(p, RowKey::FrameGen, "fsr3"));
	CHECK(Why(p, RowKey::FrameGen, "mako") == "missing:mako_package");
	CHECK(ReasonText("missing:mako_package") == "Not downloaded yet, 75 KB");
	// G67: FSR 3 always switches during play; MAKO FG when chosen at start or with Kyty's MAKO runtime and a profile,
	// else from the next start (its own program needs a device semaphore asked for at start).
	TitleCaps cs     = c;
	MakoPackage(cs)  = true;
	p                = R(cs, s);
	CHECK(O(p, RowKey::FrameGen, "mako").when == When::NextStart && O(p, RowKey::FrameGen, "fsr3").when == When::Apply);
	cs.mako_live = true;
	p            = R(cs, s);
	CHECK(O(p, RowKey::FrameGen, "mako").when == When::Apply && O(p, RowKey::FrameGen, "fsr3").when == When::Apply &&
	      O(p, RowKey::FrameGen, "fsr3_dynamic").when == When::Apply);
	cs.mako_live     = false;
	cs.mako_at_start = true;
	p                = R(cs, s);
	CHECK(O(p, RowKey::FrameGen, "mako").when == When::Apply && O(p, RowKey::FrameGen, "fsr3").when == When::Apply);
	// A row the env file sets is greyed with that reason.
	s.env_set = 1u << static_cast<unsigned>(RowKey::Upscaler);
	p         = R(c, s);
	CHECK(p.Row(RowKey::Upscaler).reason == "set_by_env");
	// Status line.
	s          = ImageSettings {};
	s.render   = {RR::Kind::Scale, 75};
	s.render_h = 1080;
	s.upscaler = UpscalerKind::Hlx;
	s.fps_cap  = 0;
	p          = R(c, s);
	CHECK(StatusLine(p, c, s, DisplayState {false, 60}) ==
	      "Renders 1080p (75 %) \xe2\x86\x92 HLX FSR 4.1.2 Lite \xe2\x86\x92 2160p \xc2\xb7 FG off \xc2\xb7 cap 60 fps");
	// The plan file is one JSON object with every row.
	const auto j = nlohmann::json::parse(PlanJson(p, c, s, DisplayState {}, 1), nullptr, false);
	CHECK(!j.is_discarded() && j["rows"].size() == static_cast<size_t>(kRowCount) && j["title"] == "PPSA38500");
	CHECK(!j.is_discarded() && j["rows"][3]["selected"] == "hlx_fsr4");
}

void DesBlock() {
	const TitleCaps c = Des();
	CHECK(!c.pssr_path);
	ImageSettings s;
	s.upscaler = UpscalerKind::Fsr3;
	Plan p     = R(c, s);
	CHECK(Shown(p, RowKey::Render) && p.Row(RowKey::Render).when == When::NextStart); // Mode backend: next start
	CHECK(!Shown(p, RowKey::Source));                                                 // no PSSR path
	CHECK(Shown(p, RowKey::Despeckle));                                               // composite route
	CHECK(!Shown(p, RowKey::FrameGen));                                               // no FG guides, no MAKO package
	CHECK(Why(p, RowKey::Output, "1800") == "no_hook");
	CHECK(Ok(p, RowKey::Output, "1440"));
	CHECK(Why(p, RowKey::Output, "1080") == "no_hook");
	{ // all of them offered: Kyty has to set the render size for another than the one its pass writes, and to one it can work with at the last pass
		TitleCaps all    = c;
		all.outputs_kyty = {1800, 1440, 1080};
		const auto why   = [&all, &s](RR::Kind kind, int value, int render_h, const char* output) {
			ImageSettings at = s;
			at.render        = {kind, value};
			at.render_h      = render_h;
			return Why(R(all, at), RowKey::Output, output);
		};
		CHECK(why(RR::Kind::Game, 0, 0, "1080") == "needs:render=fixed" && why(RR::Kind::Game, 0, 0, "1800") == "needs:render=fixed" && why(RR::Kind::Game, 0, 0, "1440") == "");
		CHECK(why(RR::Kind::Fixed, 1080, 1080, "1080") == "" && why(RR::Kind::Fixed, 720, 720, "1080") == "" && why(RR::Kind::Scale, 50, 720, "1800") == "");
		CHECK(why(RR::Kind::Scale, 100, 1440, "1800") == "needs:render=fixed" && why(RR::Kind::Scale, 100, 1440, "1440") == "" && why(RR::Kind::Fixed, 1440, 1440, "1800") == "");
		CHECK(why(RR::Kind::Scale, 67, 968, "1080") == "needs:render=fixed" && why(RR::Kind::Fixed, 1440, 1440, "1080") == "below_render");
		CHECK(why(RR::Kind::Fixed, 2160, 2160, "1800") == "below_render" && ReasonText("needs:render=fixed") == "Works only with Render resolution: Fixed");
	}
	s.upscaler = UpscalerKind::Game;
	p          = R(c, s);
	CHECK(Why(p, RowKey::Output, "1080") == "no_hook");
	TitleCaps cm    = c;
	MakoPackage(cm) = true; // MAKO FG runs on any title with its program
	p               = R(cm, s);
	CHECK(Shown(p, RowKey::FrameGen) && Why(p, RowKey::FrameGen, "fsr3") == "no_hook" && Ok(p, RowKey::FrameGen, "mako"));
	s.framegen = FrameGenMode::Mako;
	p          = R(cm, s);
	CHECK(Why(p, RowKey::MakoVariant, "flow") == "no_hook" && Why(p, RowKey::MakoVariant, "game") == "no_hook"); // Kyty's runtime needs the profile's guides
	CHECK(Why(p, RowKey::MakoHudMask, "1") == "no_hook");
}

void YoteiBlock() {
	const TitleCaps c = Yotei();
	ImageSettings   s;
	s.render = {RR::Kind::Fixed, 1440};
	Plan p   = R(c, s);
	CHECK(Shown(p, RowKey::Render) && Shown(p, RowKey::RenderValue));
	CHECK(!Shown(p, RowKey::Upscaler) && !Shown(p, RowKey::Source) && !Shown(p, RowKey::Despeckle) && !Shown(p, RowKey::FrameGen));
	CHECK(!Shown(p, RowKey::HlxBackend));
	CHECK(Shown(p, RowKey::Sharpen) && Shown(p, RowKey::FpsCap)); // every title
	CHECK(!Shown(p, RowKey::Output));
	s.render_h = 1440;
	CHECK(StatusLine(p, c, s, DisplayState {false, 60}).rfind("Renders up to 1440p (67 %)", 0) == 0);
	// Scale 90 % (G42): before the mode's best size is known, the line names the waiting choice; then its height
	TitleCaps u = c;
	u.ps5_h     = 0;
	s.render    = {RR::Kind::Scale, 90};
	s.render_h  = 0;
	p           = R(u, s);
	CHECK(StatusLine(p, u, s, DisplayState {}).rfind("Renders the game's size until Scale 90 % is ready", 0) == 0);
	u.ps5_h    = 2016;
	s.render_h = 1800;
	CHECK(StatusLine(R(u, s), u, s, DisplayState {}).rfind("Renders up to 1800p (89 %)", 0) == 0);
	// A game whose own TAA does not upscale: its last pass stretches the picture, and the line says so
	TitleCaps own     = Plain();
	own.profile       = true;
	own.own_stretches = true;
	own.ps5_h         = 1440;
	ImageSettings o;
	o.render_h = 1440;
	CHECK(StatusLine(R(own, o), own, o, DisplayState {}).rfind("Renders 1440p (PS5), stretched to 2160p \xc2\xb7 FG off", 0) == 0);
	o.upscaler = UpscalerKind::Hlx;
	CHECK(StatusLine(R(own, o), own, o, DisplayState {}).rfind("Renders 1440p (PS5) \xe2\x86\x92 HLX FSR 4.1.2 Lite \xe2\x86\x92 2160p", 0) == 0);
	s.render = {};
	s.render_h = 0;
	p        = R(c, s);
	CHECK(!Shown(p, RowKey::RenderValue)); // Game: no value row
	CHECK(p.Row(RowKey::Render).selected == 0);
}

void WolverineBlock() {
	const TitleCaps c = Wolverine();
	ImageSettings   s;
	s.upscaler = UpscalerKind::HlxDlss;
	Plan p     = R(c, s);
	CHECK(Shown(p, RowKey::Upscaler) && !Shown(p, RowKey::Despeckle) && !Shown(p, RowKey::Source));
	CHECK(Shown(p, RowKey::Render) && !Shown(p, RowKey::Lowest));
	CHECK(Ok(p, RowKey::Output, "1440"));
}

void AstroBlock() {
	const TitleCaps c = Astro();
	ImageSettings   s;
	Plan            p = R(c, s);
	CHECK(Why(p, RowKey::Render, "scale") == "no_hook"); // Tier: Fixed only
	CHECK(Ok(p, RowKey::Render, "fixed") && Ok(p, RowKey::Render, "game"));
	// (backend_live is false with a start plan, loader/renderFixedTier.h plan_h: the rows stay)
	CHECK(p.Row(RowKey::Render).when == When::NextStart && p.Row(RowKey::Render).reason.empty());
	CHECK(!Shown(p, RowKey::Output));
}

// The live scale where a change during play does not work (loader/liveRenderScale.h Changes): the rows stay, for the next start.
void LiveScaleFromTheNextStart() {
	TitleCaps     c = Ppsa38500();
	ImageSettings s;
	s.render = {RenderResolution::Kind::Fixed, 1080};
	CHECK(R(c, s).Row(RowKey::Render).when == When::Apply);
	c.backend_live = false;
	const Plan p   = R(c, s);
	CHECK(p.Row(RowKey::Render).when == When::NextStart && p.Row(RowKey::RenderValue).when == When::NextStart);
	CHECK(p.Row(RowKey::Render).reason.empty() && Shown(p, RowKey::RenderValue));
}

void SarosBlock() {
	const TitleCaps c = Saros();
	ImageSettings   s;
	Plan            p = R(c, s);
	CHECK(Shown(p, RowKey::Render) && Shown(p, RowKey::Lowest)); // DRS bounds: Lowest
	CHECK(!Shown(p, RowKey::Upscaler));
	TitleCaps other            = c;
	other.backend_unavailable = true;
	p                          = R(other, s);
	CHECK(p.Row(RowKey::Render).reason == "other_version" && !Shown(p, RowKey::Lowest));
	CHECK(ReasonText("other_version") == "Not available for this version of the game");
}

void Gt7AndPlainBlock() {
	ImageSettings s;
	Plan          p = R(Gt7(), s);
	CHECK(Shown(p, RowKey::Render) && p.Row(RowKey::Render).when == When::NextStart && !Shown(p, RowKey::Upscaler));
	p = R(Plain(), s);
	CHECK(!Shown(p, RowKey::Render) && !Shown(p, RowKey::Upscaler) && !Shown(p, RowKey::FrameGen) && !Shown(p, RowKey::Output));
	CHECK(Shown(p, RowKey::Sharpen) && Shown(p, RowKey::FpsCap));
	s.fps_cap = 1;
	CHECK(StatusLine(p, Plain(), s, DisplayState {}).find("cap: 30 fps (60 in 120 Hz mode)") != std::string::npos);
	// The menu passes the title's rate (G22).
	CHECK(StatusLine(p, Plain(), s, DisplayState {false, 60}).find("cap 30 fps") != std::string::npos);
	CHECK(StatusLine(p, Plain(), s, DisplayState {false, 120}).find("cap 60 fps") != std::string::npos);
	s.fps_cap = -1;
	CHECK(StatusLine(p, Plain(), s, DisplayState {false, 60}) ==
	      "Renders the game's size \xe2\x86\x92 Game's own \xe2\x86\x92 2160p \xc2\xb7 FG off \xc2\xb7 cap: Game's own");
}

void MemoryBlock() {
	// The measured table (upscaler-memory-diet.md 2b): fit sizes to the job; without fit the 4K layout.
	CHECK(UpscalerMiB(UpscalerKind::Fsr3, 1080, 2160, true) == 350);
	CHECK(UpscalerMiB(UpscalerKind::Fsr3, 1440, 1440, true) == 334);
	CHECK(UpscalerMiB(UpscalerKind::Fsr3, 1440, 1440, false) == 706);
	CHECK(UpscalerMiB(UpscalerKind::Qssr, 1080, 1080, true) == 46 && UpscalerMiB(UpscalerKind::Qssr, 1080, 1440, true) == 77 &&
	      UpscalerMiB(UpscalerKind::Qssr, 1440, 2160, true) == 164);
	CHECK(UpscalerMiB(UpscalerKind::Hlx, 1350, 2160, true) == 600);
	CHECK(UpscalerMiB(UpscalerKind::HlxFull, 1350, 2160, true) == -1);  // not measured
	CHECK(UpscalerNeedMiB(UpscalerKind::HlxFull, 1350, 2160, true) == 600 && UpscalerNeedMiB(UpscalerKind::HlxFull, 1440, 1440, false) == 677); // as Lite
	CHECK(UpscalerNeedMiB(UpscalerKind::Fsr3, 1080, 2160, true) == 350 && UpscalerNeedMiB(UpscalerKind::Game, 1080, 2160, true) == -1);
	CHECK(UpscalerMiB(UpscalerKind::HlxDlss, 2160, 1800, true) == 907); // 1800 counts as 2160
	CHECK(UpscalerMiB(UpscalerKind::HlxDlss, 2160, 1440, true) == 545); // render above the output: the output's row
	CHECK(UpscalerMiB(UpscalerKind::Game, 1080, 2160, true) == -1);
	// What does not fit in a known budget says so, with the MiB over it, and can be chosen all the same.
	const TitleCaps c = Ppsa38500();
	ImageSettings   s;
	s.render_h = 1080;
	s.upscaler = UpscalerKind::Fsr3;
	Plan p     = R(c, s, 400);
	CHECK(p.upscaler_mib == 350 && p.kyty_mib == 350);
	CHECK(Ok(p, RowKey::Upscaler, "fsr3"));
	CHECK(Ok(p, RowKey::Upscaler, "hlx_dlss_e") && O(p, RowKey::Upscaler, "hlx_dlss_e").memory.front() == "memory_waits:+375");
	CHECK(Ok(p, RowKey::FrameGen, "fsr3") && O(p, RowKey::FrameGen, "fsr3").memory.front() == "memory_waits:+472");
	CHECK(Ok(p, RowKey::Source, "pssr") && O(p, RowKey::Source, "pssr").mib == 660); // (for the next start: what is free now says nothing of that)
	p = R(c, s, -1);
	CHECK(Ok(p, RowKey::Upscaler, "hlx_dlss_e") && O(p, RowKey::Upscaler, "hlx_dlss_e").mib == 775);
	CHECK(MemoryLine(p, nullptr).empty() && MemoryLine(p, &p).empty()); // (no known budget: no line)
	p = R(c, s, 1000);
	CHECK(MemoryLine(p, nullptr).find("650 MB left") != std::string::npos);
	// An upscaler that is not measured: no figure for it nor for what is chosen beside it. It is judged by the one that a start counts it as. The sum says it is partial.
	p = R(c, s, 100);
	CHECK(O(p, RowKey::Upscaler, "hlx_fsr4_full").memory.front() == "memory_waits:+471" && O(p, RowKey::Upscaler, "hlx_fsr4").memory.front() == "memory_waits:+471");
	CHECK(O(p, RowKey::Upscaler, "hlx_fsr4_full").mib == -1 && !p.mib_partial);
	s.upscaler = UpscalerKind::HlxFull;
	p          = R(c, s, 1000);
	CHECK(p.mib_partial && p.upscaler_mib == 0 && O(p, RowKey::FrameGen, "fsr3").mib == -1 && O(p, RowKey::Upscaler, "fsr3").mib == 350);
	CHECK(PlanJson(p, c, s, {}, 0).find("\"value\": \"hlx_fsr4_full\", \"ok\": true, \"reason\": \"\", \"hint\": \"\", \"note\": \"\", \"note_text\": \"\", \"mib\": null") != std::string::npos);
}

void ValuesAndEngineBlock() {
	CHECK(SharpenOf("game") == -1 && SharpenOf("off") == 0 && SharpenOf("7") == 7 && SharpenOf("11") == -1 && SharpenOf("x") == -1);
	CHECK(SharpenValue(-1) == "game" && SharpenValue(0) == "off" && SharpenValue(10) == "10");
	CHECK(SharpenFromUpscalerSharpness("0.3") == 3 && SharpenFromUpscalerSharpness("off") == 0 && SharpenFromUpscalerSharpness("game") == -1);
	CHECK(SharpenFromPostFx(50) == 5 && SharpenFromPostFx(0) == -1 && SharpenFromPostFx(100) == 10);
	CHECK(StartSharpen("4", "fsr3", "0.9", "90") == 4 && StartSharpen(nullptr, nullptr, nullptr, nullptr) == -1);
	CHECK(StartSharpen("", "game", "0.3", "80") == 8 && StartSharpen(nullptr, "hlx_fsr4", "0.3", "80") == 3);
	CHECK(StartSharpen(nullptr, "game", "0.3", nullptr) == 3 && StartSharpen(nullptr, nullptr, nullptr, "50") == 5);
	CHECK(PostFxSharpen(5) == 50 && PostFxSharpen(-1) == 0 && PostFxSharpen(0) == 0);
	CHECK(UpscalerOfKey("hlx_fsr4_full") == UpscalerKind::HlxFull && UpscalerOfKey("nonsense") == UpscalerKind::Game);
	CHECK(FrameGenOfKey("mako") == FrameGenMode::Mako && FrameGenOfKey("auto") == FrameGenMode::Fsr3 && FrameGenOfKey("off") == FrameGenMode::Off);
	CHECK(FrameGenOfKey("fsr3_dynamic") == FrameGenMode::Fsr3Dynamic && FrameGenOfKey("fsr3") == FrameGenMode::Fsr3);
	// A former render preset maps to a Scale step of the PS5's 1440p on PPSA38500; its height on the PSSR route
	// (pssrUnlock.h RenderHeight, the engine's reading of the preset) stays within 3 % of the migrated choice's.
	const auto* t = Loader::PssrUnlock::Find("PPSA38500", "01.002.001");
	CHECK(t != nullptr);
	const std::vector<int> scales(std::begin(RR::kScaleSteps), std::end(RR::kScaleSteps));
	for (const char* preset: {"dlaa", "ultra_quality", "quality", "balanced", "performance", "ultra_performance"}) {
		const RR::Choice ch = PresetChoice(preset, 1440, scales);
		CHECK(ch.kind == RR::Kind::Scale);
		if (t == nullptr || ch.kind != RR::Kind::Scale) continue;
		const double was = Loader::PssrUnlock::RenderHeight(*t, preset, 0, 0);
		const double now = Loader::PssrUnlock::RenderHeight(*t, nullptr, 0, static_cast<uint32_t>(ch.value));
		CHECK(std::fabs(was - now) <= 0.03 * was);
	}
	CHECK((PresetChoice("quality", 1440, scales) == RR::Choice {RR::Kind::Scale, 100}));
	CHECK((PresetChoice("performance", 1440, scales) == RR::Choice {RR::Kind::Scale, 75}));
	CHECK((PresetChoice("quality", 0, scales) == RR::Choice {RR::Kind::Fixed, 1440})); // PS5 height unknown: Fixed
	CHECK(PresetChoice("nonsense", 1440, scales).kind == RR::Kind::Default);
	// Every Scale step and Fixed height the menu offers parses back (renderResolution.h).
	for (const int v: RR::kScaleSteps) CHECK((RR::Parse(RR::Key({RR::Kind::Scale, v}).c_str()) == RR::Choice {RR::Kind::Scale, v}));
}

std::string Get(const MenuLines& l, const char* key) {
	std::string v = "<none>";
	for (const auto& [k, val]: l) {
		if (k == key) v = val;
	}
	return v;
}

void MigrationBlock() {
	// The PPSA38500 menu file of 2026-12-18: the render size is set, so the preset only goes; CAS 50 with the game's
	// upscaler becomes Sharpening 5.
	MenuLines menu = {{"KYTY_UPSCALER", "game"},          {"KYTY_FRAMEGEN", "off"},        {"KYTY_FLIP_RATE", "0"},
	                 {"KYTY_UPSCALE_PRESET", "quality"}, {"KYTY_HLX_BACKEND", "d3d12"},   {"KYTY_RENDER_RESOLUTION", "scale:50"},
	                 {"KYTY_POSTFX_SHARPEN", "50"}};
	CHECK(MigrateMenu(&menu, 1440));
	CHECK(Get(menu, "KYTY_RENDER_RESOLUTION") == "scale:50");
	CHECK(Get(menu, "KYTY_SHARPEN") == "5");
	CHECK(Get(menu, "KYTY_UPSCALE_PRESET") == "<none>" && Get(menu, "KYTY_POSTFX_SHARPEN") == "<none>");
	CHECK(Get(menu, "KYTY_UPSCALER") == "game" && Get(menu, "KYTY_FLIP_RATE") == "0" && Get(menu, "KYTY_HLX_BACKEND") == "d3d12");
	CHECK(menu.size() == 6);
	CHECK(!MigrateMenu(&menu, 1440)); // once
	// Both sharpenings with a Kyty upscaler: the upscaler's.
	MenuLines both = {{"KYTY_UPSCALER", "fsr3"}, {"KYTY_UPSCALER_SHARPNESS", "0.3"}, {"KYTY_POSTFX_SHARPEN", "80"}};
	CHECK(MigrateMenu(&both, 1440) && Get(both, "KYTY_SHARPEN") == "3" && Get(both, "KYTY_UPSCALER_SHARPNESS") == "<none>");
	// Both with the game's upscaler: CAS.
	MenuLines cas = {{"KYTY_UPSCALER", "game"}, {"KYTY_UPSCALER_SHARPNESS", "0.3"}, {"KYTY_POSTFX_SHARPEN", "80"}};
	CHECK(MigrateMenu(&cas, 1440) && Get(cas, "KYTY_SHARPEN") == "8");
	// Only the upscaler's: kept whatever the upscaler.
	MenuLines up = {{"KYTY_UPSCALER_SHARPNESS", "off"}};
	CHECK(MigrateMenu(&up, 1440) && Get(up, "KYTY_SHARPEN") == "off");
	// A preset without a render size becomes one.
	MenuLines pr = {{"KYTY_UPSCALER", "hlx_fsr4"}, {"KYTY_UPSCALE_PRESET", "performance"}};
	CHECK(MigrateMenu(&pr, 1440) && Get(pr, "KYTY_RENDER_RESOLUTION") == "scale:75" && Get(pr, "KYTY_SHARPEN") == "<none>");
	// Frame generation's rows: a Kyty from before the two were renamed finds them too. What was not chosen has no line.
	CHECK((FrameGenLines({"game", "0", "1", "0"}) == MenuLines {{"KYTY_MAKO_FG_VARIANT", "game"}, {"KYTY_FRAMEGEN_DRAW_AHEAD", "0"}, {"KYTY_MAKO_FG_DRAW_AHEAD", "0"},
	                                                            {"KYTY_MAKO_FG_HUD_MASK", "1"}, {"KYTY_FRAMEGEN_PACE_LEAD", "0"}, {"KYTY_MAKO_FG_PACE_LEAD", "0"}}));
	CHECK(FrameGenLines({}).empty() && FrameGenLines({"", "", "", "1"}).size() == 2);
	// KYTY_SHARPEN already there wins; the old keys still go.
	MenuLines set = {{"KYTY_SHARPEN", "2"}, {"KYTY_POSTFX_SHARPEN", "90"}};
	CHECK(MigrateMenu(&set, 1440) && Get(set, "KYTY_SHARPEN") == "2" && set.size() == 1);
	// Without a known PS5 render height (Astro Bot's tiers) the preset stays; the sharpening still moves.
	MenuLines astro = {{"KYTY_UPSCALE_PRESET", "quality"}, {"KYTY_POSTFX_SHARPEN", "30"}};
	CHECK(MigrateMenu(&astro, 0) && Get(astro, "KYTY_UPSCALE_PRESET") == "quality" && Get(astro, "KYTY_SHARPEN") == "3");
	MenuLines astro2 = {{"KYTY_UPSCALE_PRESET", "quality"}};
	CHECK(!MigrateMenu(&astro2, 0) && astro2.size() == 1);
	MenuLines none = {{"KYTY_UPSCALER", "fsr3"}};
	CHECK(!MigrateMenu(&none, 1440) && none.size() == 1);
	// The game's own size, which a title default would otherwise replace, is a choice too.
	MenuLines own = {{"KYTY_UPSCALE_PRESET", "dynamic"}};
	CHECK(MigrateMenu(&own, 1440) && Get(own, "KYTY_RENDER_RESOLUTION") == "game" && own.size() == 1);
	// A preset nobody knows here (a later Kyty's, a hand's): its line is not lost, and what can move does.
	MenuLines unknown = {{"KYTY_UPSCALE_PRESET", "native_aa"}};
	CHECK(!MigrateMenu(&unknown, 1440) && Get(unknown, "KYTY_UPSCALE_PRESET") == "native_aa");
	unknown.emplace_back("KYTY_POSTFX_SHARPEN", "30");
	CHECK(MigrateMenu(&unknown, 1440) && Get(unknown, "KYTY_UPSCALE_PRESET") == "native_aa" && Get(unknown, "KYTY_SHARPEN") == "3");
	CHECK(Get(unknown, "KYTY_RENDER_RESOLUTION") == "<none>" && unknown.size() == 2 && !MigrateMenu(&unknown, 1440));
	unknown.emplace_back("KYTY_RENDER_RESOLUTION", "scale:75"); // (a size in the new key: it wins, as over every preset)
	CHECK(MigrateMenu(&unknown, 1440) && Get(unknown, "KYTY_UPSCALE_PRESET") == "<none>");
}

} // namespace

// A title whose render size comes only from preset patches (its backend off): Game / Fixed, next start (gaps.md G15).
void PresetRowsBlock() {
	using namespace Picture::Control;
	TitleCaps c;
	c.title_id    = "PPSA21564";
	c.profile     = true;
	c.preset_rows = true;
	ImageSettings s;
	Plan          p = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::Render).visible);
	CHECK(p.Row(RowKey::Render).when == When::NextStart);
	CHECK(!Ok(p, RowKey::Render, "scale")); // (not with presets)
	CHECK(Ok(p, RowKey::Render, "fixed"));
	CHECK(!p.Row(RowKey::RenderValue).visible);
	s.render = {RenderResolution::Kind::Fixed, 1440};
	p        = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::RenderValue).visible);
	CHECK(!p.Row(RowKey::Lowest).visible);
	c.preset_rows = false;
	CHECK(!Resolve(c, s, DisplayState {}, MemBudget {}).Row(RowKey::Render).visible);
}

// Another region's ID gets the title's features and costs (gaps.md G17; catalog "region_of").
void RegionBlock() {
	using namespace Picture::Control;
	CHECK(std::string(Catalog::CanonicalTitle("PPSA01547")) == "PPSA38500");
	CHECK(std::string(Catalog::CanonicalTitle("PPSA29660")) == "PPSA38500");
	CHECK(std::string(Catalog::CanonicalTitle("PPSA01342")) == "PPSA01341");
	CHECK(std::string(Catalog::CanonicalTitle("PPSA38500")) == "PPSA38500");
	CHECK(std::string(Catalog::CanonicalTitle("PPSA0154")) == "PPSA0154"); // (a prefix is not a match)
	CHECK(std::string(Catalog::CanonicalTitle("")) == "");
	CHECK(CostText(RowKey::Upscaler, "hlx_fsr4", "PPSA29660", 2160) == "Costs about 5.0 ms a frame.");
	CHECK(CostText(RowKey::Upscaler, "fsr3", "PPSA01342", 1440) == "Costs about 1.6 ms a frame.");
}

// An option's cost: this title's time at the planned output size, its memory (its own number, else the caller's), nothing
// from other titles.
void CostBlock() {
	using namespace Picture::Control;
	CHECK(CostText(RowKey::Upscaler, "hlx_fsr4", "PPSA38500", 2160, 571) == "Costs about 5.0 ms a frame and 570 MB of memory.");
	CHECK(CostText(RowKey::FrameGen, "mako", "PPSA38500", 2160, 492) == "Costs about 4.1 ms a frame and 490 MB of memory.");
	// (measured at 1440p, planned at 4K, and the reverse: no time, the memory stays)
	CHECK(CostText(RowKey::Upscaler, "fsr3", "PPSA03671", 1440) == "Costs about 1.6 ms a frame."); // (1.65 is just below the half)
	CHECK(CostText(RowKey::Upscaler, "hlx_fsr4", "PPSA03671", 1440) == "Costs about 2.9 ms a frame."); // (a case without a render size)
	CHECK(CostText(RowKey::Upscaler, "fsr3", "PPSA03671", 2160).empty() && CostText(RowKey::Upscaler, "hlx_fsr4", "PPSA03671", 2160).empty());
	CHECK(CostText(RowKey::Upscaler, "fsr3", "PPSA03671", 2160, 334) == "Uses about 330 MB of memory.");
	// HLX DLSS takes another time on each backend; the others have only one.
	CHECK(CostText(RowKey::Upscaler, "hlx_dlss_e", "PPSA38500", 2160) == "Costs about 4.4 ms a frame.");
	CHECK(CostText(RowKey::Upscaler, "hlx_dlss_e", "PPSA38500", 2160, -1, true) == "Costs about 5.4 ms a frame.");
	CHECK(CostText(RowKey::Upscaler, "hlx_fsr4", "PPSA38500", 2160, -1, true) == "Costs about 5.0 ms a frame.");
	CHECK(CostText(RowKey::Upscaler, "hlx_dlss_e", "PPSA38500", 1440).empty());
	CHECK(CostText(RowKey::FrameGen, "mako", "PPSA38500", 1440, 351) == "Uses about 350 MB of memory.");
	CHECK(CostText(RowKey::Upscaler, "hlx_dlss_e", "PPSA07631", 2160).empty());
	CHECK(CostText(RowKey::Upscaler, "hlx_dlss_e", "PPSA07631", 2160, 775) == "Uses about 780 MB of memory.");
	CHECK(CostText(RowKey::Upscaler, "game", "PPSA38500", 2160).empty() && CostText(RowKey::Upscaler, "game", "PPSA38500", 2160, 0).empty());
}

// The Sharpening step's target, as the log names it (G40), and the plan's HDR flag (G38: the menu fills it).
void SharpenTargetAndHdrBlock() {
	using namespace Picture::Control;
	CHECK(std::string(SharpenTarget(-1, true)) == "game");
	CHECK(std::string(SharpenTarget(0, false)) == "off");
	CHECK(std::string(SharpenTarget(5, true)) == "upscaler");
	CHECK(std::string(SharpenTarget(5, false)) == "cas");
	// The user's PPSA38500 file after migration: KYTY_SHARPEN=5 with the game's own upscaler goes to CAS 50.
	CHECK(StartSharpen("5", "game", nullptr, nullptr) == 5 && std::string(SharpenTarget(5, false)) == "cas");
	TitleCaps c;
	c.title_id = "PPSA38500";
	const Plan p = Resolve(c, ImageSettings {}, DisplayState {true, 60}, MemBudget {});
	CHECK(PlanJson(p, c, ImageSettings {}, DisplayState {true, 60}, 0).find("\"hdr\": true") != std::string::npos);
	CHECK(PlanJson(p, c, ImageSettings {}, DisplayState {}, 0).find("\"hdr\": false") != std::string::npos);
}

// The Sharpening step's target, as the log names it (G40).
void SharpenTargetBlock() {
	using namespace Picture::Control;
	CHECK(std::string(SharpenTarget(-1, true)) == "game");
	CHECK(std::string(SharpenTarget(0, false)) == "off");
	CHECK(std::string(SharpenTarget(5, true)) == "upscaler");
	CHECK(std::string(SharpenTarget(5, false)) == "cas");
	// KYTY_SHARPEN=5 with the game's own upscaler goes to CAS (50).
	CHECK(StartSharpen("5", "game", nullptr, nullptr) == 5 && std::string(SharpenTarget(5, false)) == "cas");
}

// The plan's HDR flag comes from DisplayState (G38: the menu fills it from the presentation).
void DisplayHdrBlock() {
	using namespace Picture::Control;
	TitleCaps c;
	c.title_id = "PPSA38500";
	const Plan p = Resolve(c, ImageSettings {}, DisplayState {true, 60}, MemBudget {});
	CHECK(PlanJson(p, c, ImageSettings {}, DisplayState {true, 60}, 0).find("\"hdr\": true") != std::string::npos);
	CHECK(PlanJson(p, c, ImageSettings {}, DisplayState {}, 0).find("\"hdr\": false") != std::string::npos);
}

// Demon's Souls with FSR 3.1 at title-defaults' upscale_output 2560x1440 (G41): the menu passes the start's output as
// the choice and as an output the title takes; the plan, the Output row and the status line say 1440p.
void StartOutputBlock() {
	using namespace Picture::Control;
	TitleCaps c;
	c.title_id     = "PPSA01341";
	c.profile      = true;
	c.backend      = Backend::Mode;
	c.ps5_h        = 1440;
	c.outputs_kyty = {1440};
	ImageSettings s;
	s.upscaler = UpscalerKind::Fsr3;
	s.output   = 1440;
	const Plan p = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.output_h == 1440);
	CHECK(p.Row(RowKey::Output).visible && p.Row(RowKey::Output).selected == OptionIndex(RowKey::Output, "1440"));
	CHECK(p.Row(RowKey::Output).options[static_cast<size_t>(OptionIndex(RowKey::Output, "1440"))].ok);
	CHECK(StatusLine(p, c, s, DisplayState {}).find("\xe2\x86\x92 1440p") != std::string::npos);
	s.output = 0; // (before: the 4K the PS5 reports)
	CHECK(StatusLine(Resolve(c, s, DisplayState {}, MemBudget {}), c, s, DisplayState {}).find("\xe2\x86\x92 2160p") != std::string::npos);
}

// The rows the env file sets (G21): the run script's KYTY_ENV_FILE_KEYS names, greyed "set_by_env".
void EnvSetBlock() {
	using namespace Picture::Control;
	CHECK(EnvSetRows(nullptr) == 0 && EnvSetRows("") == 0 && EnvSetRows("KYTY_UPSCALER_X") == 0);
	// G62: an env-set row shows the env file's value; a row it does not set, or an empty value, keeps the menu file's
	const unsigned src = EnvSetRows("KYTY_IMAGE_SOURCE");
	CHECK(EnvRowValue(src, RowKey::Source, "pssr") != nullptr && std::string(EnvRowValue(src, RowKey::Source, "pssr")) == "pssr");
	CHECK(EnvRowValue(src, RowKey::Upscaler, "hlx_fsr4") == nullptr && EnvRowValue(src, RowKey::Source, "") == nullptr);
	CHECK(EnvRowValue(src, RowKey::Source, nullptr) == nullptr && EnvRowValue(0, RowKey::Source, "pssr") == nullptr);
	const unsigned b = EnvSetRows("KYTY_UPSCALER,KYTY_FLIP_RATE");
	CHECK(b == ((1u << static_cast<unsigned>(RowKey::Upscaler)) | (1u << static_cast<unsigned>(RowKey::FpsCap))));
	// KYTY_RENDER_RESOLUTION is the render rows' key (Render, its value row, Lowest)
	CHECK((EnvSetRows("KYTY_RENDER_RESOLUTION") & (1u << static_cast<unsigned>(RowKey::Render))) != 0);
	TitleCaps c;
	c.title_id = "PPSA38500";
	c.profile  = true;
	ImageSettings s;
	s.env_set    = b;
	const Plan p = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::Upscaler).reason == "set_by_env" && p.Row(RowKey::FpsCap).reason == "set_by_env");
	CHECK(p.Row(RowKey::Sharpen).reason.empty());
}

// The render rows' steps in the plan file (G27: the menu fills them, Decky reads them), bounded at 32.
void PlanValuesBlock() {
	using namespace Picture::Control;
	TitleCaps c;
	c.title_id = "PPSA07631";
	c.backend  = Backend::Bounds;
	Plan p     = Resolve(c, ImageSettings {}, DisplayState {}, MemBudget {});
	auto& rv   = p.rows[static_cast<size_t>(RowKey::RenderValue)].values;
	for (int i = 0; i < 40; i++) rv.push_back({"scale:" + std::to_string(100 - i), std::to_string(100 - i) + " %"});
	p.rows[static_cast<size_t>(RowKey::Lowest)].values.push_back({"720", "720p"});
	const auto j = nlohmann::json::parse(PlanJson(p, c, ImageSettings {}, DisplayState {}, 0), nullptr, false);
	CHECK(!j.is_discarded() && j["backend"] == "bounds");
	for (const auto& r: j["rows"]) {
		if (r["key"] == "render_value") CHECK(r["values"].size() == 32 && r["values"][0]["value"] == "scale:100");
		if (r["key"] == "lowest") CHECK(r["values"].size() == 1 && r["values"][0]["value"] == "720");
	}
}

// Pro console mode (G28): every title, next start, greyed with its reason until Pro mode starts a game on the native path;
// the env file's line shows as "set_by_env".
void ProModeBlock() {
	using namespace Picture::Control;
	TitleCaps c;
	c.title_id = "PPSA38500";
	ImageSettings s;
	Plan p = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(!p.Row(RowKey::ProMode).visible && p.Row(RowKey::ProMode).when == When::NextStart); // (nothing a player can do with it yet)
	CHECK(p.Row(RowKey::ProMode).reason == "pro_unchecked" && p.Row(RowKey::ProMode).selected == 0);
	CHECK(!p.Row(RowKey::ProMode).options[1].ok && p.Row(RowKey::ProMode).options[0].ok);
	CHECK(ReasonText("pro_unchecked") == "PS5 Pro mode does not work yet");
	s.pro_mode = true;
	s.env_set  = EnvSetRows("KYTYPS5_TRINITY");
	p          = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::ProMode).visible && p.Row(RowKey::ProMode).reason == "set_by_env" && p.Row(RowKey::ProMode).selected == 1);
	c.pro_mode_ok = true;
	s             = ImageSettings {};
	p             = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::ProMode).visible && p.Row(RowKey::ProMode).reason.empty() && p.Row(RowKey::ProMode).options[1].ok);
}

// Fallbacks (G47): the run script's list, Kyty's store (one per row, bounded), the status line and the plan file.
void FallbackBlock() {
	using namespace Picture::Control;
	auto s = ParseFallbacks("upscaler|HLX FSR 4.1.2 Lite|Game's own|no Proton 11.0;bad;render|a||x;hdr|HDR|SDR|gamescope is not HDR");
	CHECK(s.size() == 2 && s[0].row == "upscaler" && s[0].running == "Game's own" && s[0].why == "no Proton 11.0" && s[0].source == "start");
	CHECK(s[1].row == "hdr");
	CHECK(ParseFallbacks(nullptr).empty() && ParseFallbacks("").empty() && ParseFallbacks("a|b|c").empty() && ParseFallbacks("a|b|c|d|e").empty());
	std::string many;
	for (int i = 0; i < 40; i++) many += "r" + std::to_string(i) + "|a|b|c;";
	CHECK(ParseFallbacks(many.c_str()).size() == kMaxFallbacks);
	const unsigned r0 = RunningFallbacks().Revision();
	ReportFallback("upscaler", "HLX FSR 4.1.2 Full", "HLX FSR 4.1.2 Lite", "not in this HelixSR release");
	ReportFallback("upscaler", "HLX FSR 4.1.2 Full", "HLX FSR 4.1.2 Lite", "not in this HelixSR release"); // (no news)
	CHECK(RunningFallbacks().Revision() == r0 + 1 && RunningFallbacks().All().size() == 1 && RunningFallbacks().All()[0].source == "kyty");
	ReportFallback("upscaler", "HLX FSR 4.1.2 Lite", "Game's own", "it stopped by itself"); // replaces the row's
	CHECK(RunningFallbacks().All().size() == 1 && RunningFallbacks().All()[0].running == "Game's own" && !RunningFallbacks().All()[0].waits);
	ReportFallback("upscaler", "HLX FSR 4.1.2 Lite", "Game's own", "it stopped by itself", true); // (only `waits` differs: news)
	CHECK(RunningFallbacks().Revision() == r0 + 3 && RunningFallbacks().All().size() == 1 && RunningFallbacks().All()[0].waits && !FallbackLasting(RunningFallbacks().All()[0]));
	ReportFallback("upscaler", "HLX FSR 4.1.2 Lite", "Game's own", "it stopped by itself", true);
	CHECK(RunningFallbacks().Revision() == r0 + 3);
	for (int i = 0; i < 40; i++) ReportFallback("x" + std::to_string(i), "a", "b", "c");
	CHECK(RunningFallbacks().All().size() == kMaxFallbacks);
	for (int i = 0; i < 40; i++) ClearFallback("x" + std::to_string(i));
	CHECK(RunningFallbacks().All().size() == 0); // (the upscaler one went as the oldest)
	ReportFallback("upscaler", "HLX FSR 4.1.2 Lite", "Game's own", "it stopped by itself");
	const auto m = MergeFallbacks(s, RunningFallbacks().All());
	CHECK(m.size() == 2 && m[0].row == "hdr" && m[1].row == "upscaler" && m[1].source == "kyty"); // (Kyty's wins for its row)
	TitleCaps c;
	c.title_id = "PPSA38500";
	c.profile  = true;
	Plan p     = Resolve(c, ImageSettings {}, DisplayState {}, MemBudget {});
	p.fallbacks = m;
	// The status line says what runs, the lines under it why (one text for a fallback everywhere)
	ImageSettings lite;
	lite.upscaler          = UpscalerKind::Hlx;
	const std::string line = StatusLine(p, c, lite, DisplayState {});
	CHECK(line == "Renders the game's size \xe2\x86\x92 Game's own \xe2\x86\x92 2160p \xc2\xb7 FG off \xc2\xb7 cap: Game's own");
	auto lines = FallbackLines(p.fallbacks);
	CHECK(lines.size() == 2 && lines[0] == "HDR isn't running. Using SDR instead: gamescope is not HDR." &&
	      lines[1] == "HLX FSR 4.1.2 Lite isn't running. Using Game's own instead: it stopped by itself.");
	p.fallbacks[1].waits = true;
	const auto j         = nlohmann::json::parse(PlanJson(p, c, lite, DisplayState {}, 0), nullptr, false);
	CHECK(!j.is_discarded() && j["fallbacks"].size() == 2 && j["fallbacks"][1]["running"] == "Game's own" && j["status"] == line);
	CHECK(!j.is_discarded() && j["version"] == 1 && j["fallbacks"][0]["waits"] == false && j["fallbacks"][1]["waits"] == true &&
	      j["fallbacks"][1]["text"] == "HLX FSR 4.1.2 Lite is waiting: it stopped by itself." && j["memory"]["line"] == "");
	const std::string given = "what ran";
	const auto        jg    = nlohmann::json::parse(PlanJson(p, c, lite, DisplayState {}, 0, &given), nullptr, false);
	CHECK(!jg.is_discarded() && jg["status"] == "what ran");
	ClearFallback("upscaler");
	p.fallbacks = MergeFallbacks(s, RunningFallbacks().All());
	p.fallbacks.push_back({"a", "1", "2", "", "kyty"});
	lines = FallbackLines(p.fallbacks);
	CHECK(lines.size() == 3 && lines[2] == "And 1 more." && FallbackLines({}).empty());
	// PSSR refused at start (G47 D2): the status line drops "PSSR"
	ImageSettings ps;
	ps.upscaler = UpscalerKind::Hlx;
	ps.source   = Source::Pssr;
	c.pssr_path = true;
	p           = Resolve(c, ps, DisplayState {}, MemBudget {});
	CHECK(StatusLine(p, c, ps, DisplayState {}).find("PSSR") != std::string::npos);
	p.fallbacks = ParseFallbacks("source|PSSR (as on PS5 Pro)|Standard|Pro console mode is on");
	CHECK(StatusLine(p, c, ps, DisplayState {}).find("PSSR") == std::string::npos);
	CHECK(FallbackLines(p.fallbacks)[0] == "PSSR (as on PS5 Pro) isn't running. Using Standard instead: Pro console mode is on.");
}

// What the player reads of a fallback, and what the status line makes of it.
void FallbackTextBlock() {
	using namespace Picture::Control;
	CHECK(FallbackText({"upscaler", "A", "B", "why", "kyty"}) == "A isn't running. Using B instead: why.");
	CHECK(FallbackText({"upscaler", "A", "B", "", "kyty"}) == "A isn't running. Using B instead.");
	CHECK(FallbackText({"framegen", "MAKO FG (2x)", "Off", "it could not start", "kyty"}) == "MAKO FG (2x) isn't running: it could not start.");
	CHECK(FallbackText({"framegen", "MAKO FG (2x)", "Off", "", "kyty"}) == "MAKO FG (2x) isn't running.");
	CHECK(FallbackText({"framegen_pause", "MAKO FG (2x)", "paused", "the upscaler starts first", "kyty", true}) ==
	      "MAKO FG (2x) is waiting: the upscaler starts first.");
	CHECK(FallbackText({"upscaler", "HLX FSR 4.1.2 Lite", "Game's own", "", "kyty", true}) == "HLX FSR 4.1.2 Lite is starting.");
	// A size: "is used", also where the running one is named in words
	CHECK(FallbackText({"render", "the game's own size", "1440p", "why", "start"}) == "1440p is used instead of the game's own size: why.");
	CHECK(FallbackText({"render", "1080p", "the game's own size", "", "start"}) == "The game's own size is used instead of 1080p.");
	CHECK(FallbackText({"output", "1440p", "4K", "why", "start"}) == "4K is used instead of 1440p: why.");
	// Nothing the player chose: one sentence, a notice of its own, and no row is set back for it.
	const Fallback hud {"framegen_hud", "", "The HUD moves", "why", "kyty"};
	CHECK(FallbackText(hud) == "The HUD moves: why." && FallbackLasting(hud) && FallbackRow(hud.row) == RowKey::Count);
	CHECK(RunningName({hud}, RowKey::FrameGen, "MAKO FG (2x)") == "MAKO FG (2x)");
	// A frame generation that failed is not also listed as waiting.
	const Fallback failed {"framegen", "MAKO FG (2x)", "Off", "it could not start", "kyty"};
	const Fallback pause {"framegen_pause", "MAKO FG (2x)", "paused", "the upscaler starts first", "kyty", true};
	const Fallback inputs {"framegen_inputs", "MAKO FG (2x)", "paused", "it can't use the picture of this scene", "kyty", true};
	CHECK(FallbackLines({pause, inputs, failed}).size() == 1 && FallbackLines({pause, inputs, failed})[0] == FallbackText(failed));
	CHECK(FallbackLines({pause, inputs}).size() == 2);
	// The menu's "Now: ...": what runs, nothing while it waits; a failure counts before a pause.
	CHECK(RunningName({}, RowKey::Upscaler, "HLX FSR 4.1.2 Lite") == "HLX FSR 4.1.2 Lite");
	CHECK(RunningName({{"upscaler", "HLX FSR 4.1.2 Lite", "Game's own", "why", "kyty"}}, RowKey::Upscaler, "HLX FSR 4.1.2 Lite") == "Game's own");
	CHECK(RunningName({{"upscaler", "HLX FSR 4.1.2 Lite", "Game's own", "why", "kyty", true}}, RowKey::Upscaler, "HLX FSR 4.1.2 Lite").empty());
	CHECK(RunningName({{"upscaler", "HLX FSR 4.1.2 Lite", "Off", "why", "kyty"}}, RowKey::Upscaler, "HLX FSR 4.1.2 Lite") == "no upscaler");
	CHECK(RunningName({pause}, RowKey::FrameGen, "MAKO FG (2x)").empty() && RunningName({pause, failed}, RowKey::FrameGen, "MAKO FG (2x)") == "Off");
	CHECK(RunningName({failed}, RowKey::Upscaler, "Game's own") == "Game's own");
	// The status line: the running upscaler's name, the frame generation's state, the running output size.
	TitleCaps c;
	c.title_id  = "TEST00001";
	c.profile   = true;
	c.fg_guides = true;
	c.pssr_path = true;
	ImageSettings s;
	s.upscaler = UpscalerKind::Hlx;
	s.source   = Source::Pssr;
	s.framegen = FrameGenMode::Fsr3;
	Plan p     = Resolve(c, s, DisplayState {}, MemBudget {});
	p.output_h = 1080;
	CHECK(StatusLine(p, c, s, DisplayState {}).find("HLX FSR 4.1.2 Lite \xe2\x86\x92 1080p \xc2\xb7 FG FSR 3.1.4 FG (2x)") != std::string::npos);
	p.fallbacks = {{"upscaler", "HLX FSR 4.1.2 Lite", "Plain scaling (softer)", "", "kyty", true}, pause};
	CHECK(StatusLine(p, c, s, DisplayState {}).find("\xc2\xb7 PSSR \xe2\x86\x92 Plain scaling (softer) \xe2\x86\x92 1080p \xc2\xb7 FG waits") != std::string::npos);
	p.fallbacks.push_back(failed);
	CHECK(StatusLine(p, c, s, DisplayState {}).find("\xc2\xb7 FG off") != std::string::npos);
	p.fallbacks = {inputs};
	CHECK(StatusLine(p, c, s, DisplayState {}).find("\xc2\xb7 FG waits") != std::string::npos);
}

// A title with a PSSR route and no upscaler profile (PPSA07631 01.005.002, 2026-12-20): Kyty's upscalers run only on the
// route, so the Upscaler row shows, a Kyty upscaler means Image source PSSR (Standard greyed), the sizes of Upscale to
// run on the route, all from the next start.
void PssrOnlyTitle() {
	using namespace Picture::Control;
	TitleCaps c;
	c.title_id     = "PPSA07631";
	c.profile      = false;
	c.pssr_path    = Loader::PssrUnlock::Find("PPSA07631", "01.005.002") != nullptr;
	c.outputs_kyty = {1800, 1440}; // (the run script's KYTY_MENU_OUTPUT_HLX for a title with a route)
	CHECK(c.pssr_path);
	ImageSettings s;
	Plan p = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::Upscaler).visible && p.Row(RowKey::Upscaler).when == When::NextStart);
	CHECK(p.Row(RowKey::Source).visible && p.Row(RowKey::Source).selected == 0); // (the game's own upscaler: Standard,
	CHECK(Ok(p, RowKey::Source, "standard") && Why(p, RowKey::Source, "pssr") == "not_with:upscaler=game"); // PSSR greyed)
	s.upscaler = UpscalerKind::Hlx;
	p          = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::Source).visible && p.Row(RowKey::Source).selected == 1);
	CHECK(Why(p, RowKey::Source, "standard") == "no_hook" && Ok(p, RowKey::Source, "pssr"));
	CHECK(Ok(p, RowKey::Upscaler, "game")); // (Standard is greyed: the game's own is the way back from the route)
	auto open      = c; // the path is open in this start: another upscaler of Kyty's, or another output, with Apply
	open.pssr_runs = open.output_apply = true;
	const Plan  runs    = Resolve(open, s, DisplayState {}, MemBudget {});
	const auto& options = runs.Row(RowKey::Upscaler).options;
	CHECK(runs.Row(RowKey::Upscaler).when == When::Apply && options[static_cast<size_t>(UpscalerKind::Fsr3)].when == When::Apply);
	CHECK(options[static_cast<size_t>(UpscalerKind::Game)].when == When::NextStart && runs.Row(RowKey::Output).when == When::Apply);
	CHECK(runs.Row(RowKey::Source).when == When::NextStart);
	CHECK(Ok(p, RowKey::Output, "1440") && p.source_mib == Catalog::kPssrMiB);
	CHECK(StatusLine(p, c, s, DisplayState {}).find("\xc2\xb7 PSSR") != std::string::npos);
	// MAKO FG's own program is not on the route, and Kyty's variants need a profile: only the game's own upscaler lets it run.
	MakoPackage(c) = c.mako_program = true;
	s.framegen                      = FrameGenMode::Mako;
	s.mako_kyty                     = false;
	p                               = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(Why(p, RowKey::FrameGen, "mako") == "needs:upscaler=game" && Why(p, RowKey::MakoVariant, "program") == "needs:upscaler=game");
	CHECK(Why(p, RowKey::Source, "pssr") == "needs:framegen=off");
	s.upscaler = UpscalerKind::Game;
	p          = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(Ok(p, RowKey::FrameGen, "mako") && Ok(p, RowKey::MakoVariant, "program"));
}

// G47 commit 3: what the start cannot run is greyed beforehand with its reason (A1, A2, B8, B9).
void GreyBeforehandBlock() {
	using namespace Picture::Control;
	TitleCaps c;
	c.title_id     = "PPSA38500";
	c.profile      = true;
	c.outputs_kyty = {1800, 1440};
	ImageSettings s;
	c.hlx_missing = "missing:proton";
	Plan p        = Resolve(c, s, DisplayState {}, MemBudget {});
	const auto& u = p.Row(RowKey::Upscaler).options;
	CHECK(u[0].ok && u[1].ok && u[2].ok && !u[3].ok && u[3].reason == "missing:proton" && !u[4].ok && !u[5].ok);
	CHECK(ReasonText("missing:proton") == "Needs Proton 11.0: install it from Steam");
	c.hlx_missing = "";
	auto& qssr_miss = c.library_missing[static_cast<size_t>(UpscalerKind::Qssr)];
	qssr_miss       = true;
	{
		const Plan  pq = Resolve(c, s, DisplayState {}, MemBudget {});
		const auto& q  = pq.Row(RowKey::Upscaler).options;
		CHECK(!q[2].ok && q[2].reason == "missing:qssr" && q[3].ok);
	}
	qssr_miss     = false;
	auto& dlss    = c.library_missing[static_cast<size_t>(UpscalerKind::HlxDlss)];
	dlss          = true; // G65: HLX DLSS not built here: greyed with when that happens, the other HLX ones offered
	{
		const Plan  pd = Resolve(c, s, DisplayState {}, MemBudget {});
		const auto& d  = pd.Row(RowKey::Upscaler).options;
		CHECK(d[3].ok && d[4].ok && !d[5].ok && d[5].reason == "missing:hlx_dlss");
		CHECK(ReasonText("missing:hlx_dlss").find("at the next game start") != std::string::npos);
	}
	dlss          = false;
	c.hlx_missing = "missing:proton";
	CHECK(ReasonText("missing:hlx_helper") == "Its files are missing on this PC" && ReasonText("missing:helixsr") == ReasonText("missing:hlx_helper"));
	c.hlx_missing        = "";
	c.sdr_composite_only = true;
	DisplayState hdr;
	hdr.hdr = true;
	p       = Resolve(c, s, hdr, MemBudget {});
	CHECK(p.Row(RowKey::Upscaler).options[0].ok && !p.Row(RowKey::Upscaler).options[1].ok && p.Row(RowKey::Upscaler).options[1].reason == "sdr_only");
	p = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::Upscaler).options[1].ok && p.Row(RowKey::Upscaler).options[2].ok);
	c.sdr_composite_only = false;
	s.upscaler           = UpscalerKind::Hlx;
	s.render_h           = 1656; // (Ultra Quality's)
	p                    = Resolve(c, s, DisplayState {}, MemBudget {});
	const auto& out      = p.Row(RowKey::Output);
	CHECK(!out.options[static_cast<size_t>(OptionIndex(RowKey::Output, "1440"))].ok && out.options[static_cast<size_t>(OptionIndex(RowKey::Output, "1440"))].reason == "below_render");
	CHECK(out.options[static_cast<size_t>(OptionIndex(RowKey::Output, "1800"))].ok);
	TitleCaps t;
	t.title_id = "PPSA01341";
	t.backend  = Backend::Table;
	t.output_h = 1080;
	p          = Resolve(t, ImageSettings {}, DisplayState {}, MemBudget {});
	CHECK(!p.Row(RowKey::Render).options[1].ok && ReasonText(p.Row(RowKey::Render).options[1].reason) == "Works only with Upscale to: 4K");
	CHECK(!p.Row(RowKey::Render).options[2].ok && p.Row(RowKey::Render).options[0].ok);
	t.output_h = 2160;
	p          = Resolve(t, ImageSettings {}, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::Render).options[1].ok && p.Row(RowKey::Render).options[2].ok);
}

// G37: dynamic 60 is its own option; a dynamic-only profile greys 2x; the PSSR route takes fixed 2x only (until G32).
void DynamicFgBlock() {
	using namespace Picture::Control;
	TitleCaps c;
	c.title_id  = "TEST00001";
	c.profile   = true;
	c.fg_guides = true;
	ImageSettings s;
	Plan p = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::FrameGen).options[2].ok && p.Row(RowKey::FrameGen).options[1].ok);
	CHECK(p.Row(RowKey::FrameGen).options[2].when == When::Apply);
	c.fg_dynamic_only = true;
	s.framegen        = FrameGenMode::Fsr3Dynamic;
	p                 = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(!p.Row(RowKey::FrameGen).options[1].ok && p.Row(RowKey::FrameGen).options[1].reason == "dynamic_only");
	CHECK(p.Row(RowKey::FrameGen).selected == 2 && p.Row(RowKey::FrameGen).options[2].ok);
	CHECK(ReasonText("dynamic_only") == "This game supports only the dynamic mode");
	CHECK(StatusLine(p, c, s, DisplayState {}).find("FG FSR 3.1.4 FG (dynamic 60)") != std::string::npos);
	TitleCaps g;
	g.title_id  = "PPSA38500";
	g.profile   = true;
	g.fg_guides = true;
	g.pssr_path = true;
	ImageSettings ps;
	ps.upscaler = UpscalerKind::Hlx;
	ps.source   = Source::Pssr;
	p           = Resolve(g, ps, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::FrameGen).options[1].ok && p.Row(RowKey::FrameGen).options[2].ok); // (dynamic 60 on the PSSR route, G32)
	ps.source   = Source::Standard;
	ps.framegen = FrameGenMode::Fsr3Dynamic;
	p           = Resolve(g, ps, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::Source).options[1].ok); // (PSSR source with dynamic 60, G32)
}

// MAKO FG at the dynamic cadence (gaps.md G52): greyed until the build has it, then needs the package, the profile's
// guides and Kyty's runtime; 2x's pacing rows are not shown with it.
void MakoDynamicBlock() {
	using namespace Picture::Control;
	CHECK(FrameGenOfKey("mako_dynamic") == FrameGenMode::MakoDynamic);
	TitleCaps c;
	c.title_id     = "TEST00001";
	c.profile      = true;
	c.fg_guides    = true;
	MakoPackage(c) = true;
	ImageSettings s;
	Plan p = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(!p.Row(RowKey::FrameGen).options[4].ok && p.Row(RowKey::FrameGen).options[4].reason == "missing:mako_dynamic");
	CHECK(ReasonText("missing:mako_dynamic") == "Not part of this version of Kyty");
	c.mako_dynamic = true;
	p              = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::FrameGen).options[4].ok && p.Row(RowKey::FrameGen).options[4].when == When::NextStart);
	c.mako_at_start = true;
	s.framegen      = FrameGenMode::MakoDynamic;
	p               = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(p.Row(RowKey::FrameGen).selected == 4 && p.Row(RowKey::FrameGen).options[4].when == When::Apply);
	CHECK(p.Row(RowKey::MakoVariant).visible && p.Row(RowKey::MakoHudMask).visible);
	CHECK(!p.Row(RowKey::RealDrawAhead).visible && !p.Row(RowKey::RealPaceLead).visible);
	CHECK(!p.Row(RowKey::MakoVariant).options[2].ok);
	s.mako_kyty = false;
	p           = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(!p.Row(RowKey::FrameGen).options[4].ok && p.Row(RowKey::FrameGen).options[4].reason == "not_with_mako_program");
	c.fg_guides = false;
	s.mako_kyty = true;
	p           = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(!p.Row(RowKey::FrameGen).options[4].ok);
}

// A profile shipped for a title ID it was not checked on (game.untested_title_ids: gaps.md G18, G29): usable, marked.
void UntestedBlock() {
	using namespace Picture::Control;
	TitleCaps c = Des();
	c.fg_guides = true; // (the menu offers FSR 3 on every title with a profile)
	ImageSettings s;
	Plan p = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(O(p, RowKey::Upscaler, "hlx_fsr4").note.empty() && O(p, RowKey::FrameGen, "fsr3").note.empty());
	c.profile_untested = true;
	p                  = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(Ok(p, RowKey::Upscaler, "hlx_fsr4") && O(p, RowKey::Upscaler, "hlx_fsr4").note == "untested");
	CHECK(Ok(p, RowKey::Upscaler, "fsr3") && O(p, RowKey::Upscaler, "fsr3").note == "untested");
	CHECK(O(p, RowKey::Upscaler, "game").note.empty()); // (the game's own runs without the profile)
	CHECK(Ok(p, RowKey::FrameGen, "fsr3") && O(p, RowKey::FrameGen, "fsr3").note == "untested");
	CHECK(PlanJson(p, c, s, DisplayState {}, 0).find("\"note_text\": \"Not tested with this game yet\"") != std::string::npos);
	c.profile = false; // (no profile: no upscaler row to mark)
	p         = Resolve(c, s, DisplayState {}, MemBudget {});
	CHECK(O(p, RowKey::Upscaler, "hlx_fsr4").note.empty());
}

// KYTY_MAKO_FG_VARIANT, and the two older switches without it (graphics/picture/control/makoVariant.h).
static void test_mako_variant() {
	namespace MV = Picture::Control::MakoVariant;
	using K      = MV::Kind;
	CHECK(MV::From(nullptr, nullptr, nullptr, false) == K::Flow); // nothing set: Kyty on FSR 3 optical flow
	CHECK(MV::From("game", nullptr, nullptr, false) == K::Game && MV::From("program", nullptr, nullptr, false) == K::Program);
	CHECK(MV::From("flow", "host", "game", true) == K::Flow); // the variant wins over the older switches
	CHECK(MV::From(nullptr, "host", nullptr, false) == K::Program && MV::From("", "kyty", "game", true) == K::Game);
	CHECK(MV::From(nullptr, nullptr, nullptr, true) == K::Program); // KYTY_MAKO_FG_HOST alone: the program, as before
	CHECK(MV::From(nullptr, "kyty", nullptr, true) == K::Flow && MV::From(nullptr, nullptr, "flow", false) == K::Flow);
	CHECK(std::strcmp(MV::Value(K::Program), "program") == 0 && std::strcmp(MV::Value(K::Flow), "flow") == 0);
	// What runs now: a change counts the epoch up once (the presenter then makes a new generator), no change does not
	const K        now = MV::Current();
	const uint32_t e0  = MV::Epoch().load();
	MV::SetCurrent(now);
	CHECK(MV::Epoch().load() == e0);
	MV::SetCurrent(now == K::Game ? K::Flow : K::Game);
	CHECK(MV::Epoch().load() == e0 + 1 && MV::Current() != now);
	MV::SetCurrent(now);
	CHECK(MV::Epoch().load() == e0 + 2 && MV::Current() == now);
}

// The Graphics tab's MAKO FG model row reads kytyps5_mako.py's status file (graphics/presentation/makoModel.h).
void MakoStatusLines() {
	namespace MM = Libs::Graphics::MakoModel;
	MM::Status s = MM::ParseLine("running 37000 77056 transport.spv");
	CHECK(s.job == MM::Job::Running && s.done == 37000 && s.total == 77056 && s.file == "transport.spv");
	CHECK(MM::Fraction(s) > 0.48f && MM::Fraction(s) < 0.49f);
	s = MM::ParseLine("running 0 77056 -");
	CHECK(s.job == MM::Job::Running && MM::Fraction(s) == 0.0f && s.file == "-");
	s = MM::ParseLine("running 9 3 x"); // (more done than in all: no bar)
	CHECK(s.job == MM::Job::Running && s.total == 0 && MM::Fraction(s) == 0.0f);
	s = MM::ParseLine("ok MAKO FG V1.33 model downloaded");
	CHECK(s.job == MM::Job::Done && s.text == "MAKO FG V1.33 model downloaded");
	s = MM::ParseLine("error cancelled: nothing changed");
	CHECK(s.job == MM::Job::Failed && s.text == "cancelled: nothing changed");
	CHECK(MM::ParseLine("").job == MM::Job::None && MM::ParseLine("what 1 2").job == MM::Job::None);
	CHECK(MM::kBytes == 74224 + 914 + 1918);
	CHECK(MM::kProgramBytes == 23808648 + 61528 + 1348 + 1918 + 914 + 74224 + 53432 + 59752);
	s = MM::ParseLine("running 12000000 24061764 mako-fg-host");
	CHECK(s.job == MM::Job::Running && s.file == "mako-fg-host" && MM::Fraction(s) > 0.49f && MM::Fraction(s) < 0.51f);
}

// G66: which fallbacks get the dialog, and the value their row is set back to.
void FallbackRevert() {
	const auto fb = [](const char* row, const char* running) { return Fallback {row, "asked", running, "why", "kyty"}; };
	CHECK(!FallbackLasting(fb("framegen", "paused")) && FallbackLasting(fb("framegen", "Off")) && FallbackLasting(fb("upscaler", "Game's own")));
	CHECK(FallbackRow("framegen_pause") == RowKey::FrameGen && FallbackRow("framegen_inputs") == RowKey::FrameGen && FallbackRow("framegen_room") == RowKey::FrameGen);
	CHECK(FallbackText({"framegen_room", "FSR 3.1.4 FG (2x)", "paused", "the game already fills this screen's refresh rate", "kyty", true}) ==
	      "FSR 3.1.4 FG (2x) is waiting: the game already fills this screen's refresh rate.");
	CHECK(FallbackRow("upscaler") == RowKey::Upscaler && FallbackRow("framegen_cadence") == RowKey::FrameGen && FallbackRow("hdr") == RowKey::Count &&
	      FallbackRow("present_mode") == RowKey::Count && FallbackRow("hlx_backend") == RowKey::HlxBackend);
	using V = std::pair<bool, std::string>;
	CHECK(FallbackRunningValue(fb("source", "Standard")) == V(true, "standard"));
	CHECK(FallbackRunningValue(fb("output", "4K")) == V(true, ""));
	CHECK(FallbackRunningValue(fb("hlx_backend", "D3D12")) == V(true, "d3d12"));
	CHECK(FallbackRunningValue(fb("framegen", "Off")) == V(true, "off"));
	for (const auto mode: {FrameGenMode::Fsr3Dynamic, FrameGenMode::MakoDynamic}) CHECK(FallbackRunningValue(fb("framegen_cadence", FrameGenName(mode))) == V(true, FrameGenKey(mode)));
	CHECK(!FallbackRunningValue(fb("framegen", FrameGenName(FrameGenMode::Fsr3))).first && !FallbackRunningValue(fb("framegen_cadence", "")).first);
	CHECK(FallbackRunningValue(fb("render", "the game's own size")) == V(true, "game"));
	CHECK(FallbackRunningValue(fb("render", "720p")) == V(true, "fixed:720"));
	CHECK(!FallbackRunningValue(fb("render", "Quality")).first && !FallbackRunningValue(fb("render", "the upscaler's own size")).first);
	CHECK(!FallbackRunningValue(fb("upscaler", "Game's own")).first && !FallbackRunningValue(fb("hdr", "SDR")).first);
}

int main() {
	setenv("KYTY_TITLE_PROFILES_DIR", KYTY_TITLE_PROFILES, 1); // (loader/pssrUnlockFile.h)
	CatalogMatchesJson();
	DynamicFgBlock();
	MakoDynamicBlock();
	PssrOnlyTitle();
	GreyBeforehandBlock();
	Ppsa38500Block();
	DesBlock();
	YoteiBlock();
	WolverineBlock();
	AstroBlock();
	LiveScaleFromTheNextStart();
	SarosBlock();
	Gt7AndPlainBlock();
	MemoryBlock();
	ValuesAndEngineBlock();
	MigrationBlock();
	RegionBlock();
	CostBlock();
	UntestedBlock();
	PresetRowsBlock();
	FallbackBlock();
	FallbackTextBlock();
	ProModeBlock();
	PlanValuesBlock();
	EnvSetBlock();
	MakoStatusLines();
	FallbackRevert();
	StartOutputBlock();
	DisplayHdrBlock();
	SharpenTargetBlock();
	SharpenTargetAndHdrBlock();
	test_mako_variant();
	if (g_failed != 0) {
		std::fprintf(stderr, "ImagePipelineTests: %d failed\n", g_failed);
		return 1;
	}
	std::printf("ImagePipelineTests: all passed\n");
	return 0;
}
