// The image pipeline's resolver (image-pipeline-design.md sections 3-5): one pure function that turns what a title can
// do (TitleCaps), what the player chose (ImageSettings), the display and the memory budget into a Plan: for every row
// of the catalog (beta/image-options.json, compiled in as imageOptionsCatalog.h) whether it shows, when a change takes
// effect, and for every option of it either ok or off with a reason code:
//   no_hook                   the title has no hook for it
//   memory:+<MiB>             Kyty's additions would exceed the title's budget by that much (only where one is known)
//   needs:<row>=<value>       another row must have that value first
//   not_with:<row>=<value>    another row's value blocks it
//   hdr_only, sdr_only        only in that display mode
//   untested                  not checked on this title
//   missing:<what>            files not on this PC (missing:mako_package, missing:hlx_full, missing:hlx_dlss)
// An option that stays usable can carry a note, a code from the same list: `untested` where the upscaler profile is
// shipped for this title ID without a check on it (another region's copy, the profile's game.untested_title_ids).
// A row whose options make no sense in a state is hidden (Image source without a Kyty upscaler or a PSSR path); an
// option blocked by another row is greyed with the reason naming that row (decided 2026-12-18).
//
// The resolver drives the Home menu's Graphics tab and Decky's game page (they replaced the former rows on 2026-12-18;
// not switchable). This round it drives the UI only; the engine keeps applying its own rules (nativeUpscaler.cpp,
// pssrUnlockInstall.h, the run script), which the rules here mirror.
#pragma once

#include "loader/renderResolution.h"

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ImagePipeline {

// The catalog's rows, in its order (tests check the names against imageOptionsCatalog.h).
enum class RowKey : uint8_t {
	Render,
	RenderValue,
	Lowest,
	Upscaler,
	Source,
	Sharpen,
	Despeckle,
	FrameGen,
	Output,
	FpsCap,
	HlxBackend,
	Fit,
	MakoVariant,
	MakoDrawAhead,
	MakoHudMask,
	MakoPaceLead,
	ProMode,
	Count
};
constexpr int kRowCount = static_cast<int>(RowKey::Count);

// The render-size backends (the Home menu's RrBackend, in its order).
enum class Backend : uint8_t { None, Live, Table, Step, Mode, Bounds, Tier };
// The Upscaler row's options in catalog order (menu-file values game, fsr3, hlx_fsr4, hlx_fsr4_full, hlx_dlss_e).
enum class Upscaler : uint8_t { Game, Fsr31, Fsr4Lite, Fsr4Full, Dlss, Count };
enum class Source : uint8_t { Standard, Pssr };
enum class FrameGen : uint8_t { Off, Fsr3, Fsr3Dynamic, Mako, MakoDynamic, Lsfg }; // (catalog order: off, fsr3, fsr3_dynamic, mako, mako_dynamic, lsfg)
enum class When : uint8_t { Live, Apply, NextStart };

struct TitleCaps {
	std::string      title_id;
	Backend          backend             = Backend::None;
	bool             backend_unavailable = false; // another version than the one the backend's controls were found in
	bool             backend_live        = false; // the backend changes the size during play (with the upscaler in use)
	bool             profile             = false; // an upscaler profile for this executable (the upscaler rows)
	bool             profile_untested    = false; // that profile was not checked on this title ID (run script KYTY_MENU_PROFILE_UNTESTED)
	bool             despeckle_route     = false; // the composite route's scene clean-up applies (NativeUpscaler::DespeckleApplies)
	std::vector<int> outputs_kyty;                // output heights a Kyty upscaler takes here (1800, 1440)
	std::vector<int> outputs_game;                // output heights checked with the game's own upscaler (1080)
	bool             pssr_path       = false;     // the executable has a PSSR path Kyty opens (loader/pssrUnlock.h)
	bool             pssr_live       = false;     // and the live render scale runs on it (KYTY_PSSR_LIVE, LiveRenderScale::Pssr)
	bool             fg_guides       = false;     // the profile gives depth and motion (FSR 3 frame generation, MAKO FG in Kyty)
	bool             hudless         = false;     // the profile gives a HUD-less frame (MAKO FG's HUD mask)
	bool             mako_package    = false;     // the MAKO FG program or model package is on this PC
	bool             mako_program    = false;     // MAKO FG's own program is on this PC (KYTY_MAKO_FG_HOST, or downloaded)
	bool             mako_at_start   = false;     // KYTY_FRAMEGEN=mako at start (MAKO FG's own program can run only then)
	bool             mako_live       = false;     // MAKO FG can start during play: Kyty's MAKO runtime and a title profile (G67)
	bool             mako_dynamic    = false;     // this Kyty runs MAKO FG at the dynamic cadence (KYTY_MAKO_DYNAMIC; gaps.md G52)
	std::string      lsfg_missing    = "missing:lsfg_build"; // why LSFG cannot run here (missing:lsfg_library, _dll), empty: it can
	bool             fg_dynamic_only = false;     // the profile sets framegen_cadence: dynamic_only (none today; G37)
	bool             hlx_full        = true;      // HLX FSR 4.1.2 Full's DLL is in the HelixSR release
	bool             hlx_dlss        = true;      // HLX DLSS's network is built on this PC (dlls/hlx-dlss/helixsr.dll)
	std::string      hlx_missing;                 // the run script could not set HLX up: its reason code (KYTY_HLX_MISSING)
	bool             sdr_composite_only = false;  // the profile's composite route has no HDR pass (upscale_composite.hdr)
	bool             hlx_backend_row = false;     // the HLX helper has its Vulkan route (the HLX DLSS backend row)
	bool             preset_rows     = false;     // no backend, but render preset patches for the next start (gaps.md G15)
	int              ps5_h           = 0;         // the game's own render height now (0 unknown)
	int              output_h        = 2160;      // the title's output height
	bool             pro_mode_ok     = false;     // PS5 Pro mode (--trinity) started a game on the native path: none yet (G28)
};

struct ImageSettings {
	RenderResolution::Choice render {};       // Default shows as Game
	int                      render_h  = 0;   // the height the choice comes to (0 unknown)
	Upscaler                 upscaler  = Upscaler::Game;
	Source                   source    = Source::Standard;
	int                      sharpen   = -1;  // -1 Game, 0 Off, 1..10
	int                      despeckle = 1;   // 0 off, 1 specks, 2 specks and glints
	FrameGen                 framegen  = FrameGen::Off;
	int                      output    = 0;   // 0 the title's (4K), 1800, 1440, 1080
	int                      fps_cap   = -1;  // -1 the game's, 0 every refresh, 1 every 2nd, 2 every 3rd
	bool                     hlx_vulkan = false;
	bool                     fit        = false; // KYTY_UPSCALER_FIT
	// The MAKO FG variant row (makoVariant.h): flow = kyty && flow, game = kyty && !flow, program = !kyty.
	bool                     mako_kyty       = true; // Kyty's runtime (false: MAKO FG's own program)
	bool                     mako_flow       = true;  // with Kyty's runtime: FSR 3 optical flow (false: the title's motion vectors)
	bool                     mako_draw_ahead = true; // KYTY_MAKO_FG_DRAW_AHEAD, _HUD_MASK, _PACE_LEAD (on by default)
	bool                     mako_hud_mask   = true;
	bool                     mako_pace_lead  = true;
	bool                     pro_mode        = false; // KYTYPS5_TRINITY=1 (the env file; Pro console mode row)
	unsigned                 env_set    = 0;  // bit (1 << RowKey): the env file sets that row (greyed, it wins)
};

struct DisplayState {
	bool hdr        = false;
	int  refresh_hz = 0; // 0: not known (the status line names the cap in words)
};

struct MemBudget {
	int budget_mib = -1; // what the title leaves for Kyty's additions; < 0: not known (no memory rule)
};

struct OptionState {
	bool        ok = true;
	std::string reason;          // a code (above); empty when ok
	std::string note;            // a code (above) on an option that is ok: shown with it, does not grey it (untested)
	int         mib  = -1;       // Kyty's additions with this option (upscaler, source, framegen, output rows); -1 none
	When        when = When::Live;
};
struct Value { // a step of a row whose options are the title's (render_value, lowest): filled by the caller
	std::string value, label;
};
struct RowPlan {
	bool                     visible  = false;
	When                     when     = When::Live;
	int                      selected = -1; // index of the chosen option (rows with catalog options)
	std::string              reason;        // the whole row: set_by_env, no_hook (another version)
	std::vector<OptionState> options;       // one per catalog option
	std::vector<Value>       values;        // render_value, lowest
};
// A choice that does not run as asked (gaps.md G47; design decision 9, no silent fallbacks): the status line says
// "asked X, running Y: why", the plan file lists it for Decky, and the menu shows a notice when Kyty reports one.
struct Fallback {
	std::string row;            // the catalog row key ("upscaler", "render", ...), or "hdr", "present_mode"
	std::string asked, running; // as the player reads them ("HLX FSR 4.1.2 Full", "Game's own")
	std::string why;            // the reason, as text
	std::string source;         // "start" (the run script's KYTY_FALLBACKS) or "kyty" (reported at run time)
};
constexpr size_t kMaxFallbacks = 16;
struct Plan {
	std::array<RowPlan, kRowCount> rows {};
	std::vector<Fallback>          fallbacks; // what runs other than asked (the caller fills it: KYTY_FALLBACKS, Fallbacks())
	int  upscaler_mib = 0, framegen_mib = 0, source_mib = 0; // Kyty's additions for the settings (known parts)
	int  kyty_mib     = 0;
	bool mib_partial  = false; // a part is not measured
	int  budget_mib   = -1;
	int  output_h     = 2160;  // the upscaled image's height
	[[nodiscard]] const RowPlan& Row(RowKey k) const { return rows[static_cast<size_t>(k)]; }
	[[nodiscard]] RowPlan&       Row(RowKey k) { return rows[static_cast<size_t>(k)]; }
};

Plan Resolve(const TitleCaps& caps, const ImageSettings& want, const DisplayState& disp, const MemBudget& mem);

// ---- fallbacks ----
// The run script's KYTY_FALLBACKS: entries "row|asked|running|why" separated by ';' (the run script keeps '|' and ';'
// out of the fields). Malformed entries are skipped; at most kMaxFallbacks; source "start".
std::vector<Fallback> ParseFallbacks(const char* v);
// Kyty's own at run time (any thread): one per row (a newer report replaces it), at most kMaxFallbacks (the oldest
// goes), source "kyty"; each report or clear bumps FallbackRevision and writes one stderr line. ClearFallback: the row
// runs as asked again.
void                  ReportFallback(const std::string& row, const std::string& asked, const std::string& running, const std::string& why);
void                  ClearFallback(const std::string& row);
std::vector<Fallback> Fallbacks();
unsigned              FallbackRevision();
// The start's and Kyty's, Kyty's winning for a row both name; bounded.
std::vector<Fallback> MergeFallbacks(const std::vector<Fallback>& start, const std::vector<Fallback>& kyty);
// One fallback as the status line and the notice say it: "asked X, running Y: why".
std::string FallbackText(const Fallback& f);
// Whether a fallback lasts: the Home menu shows it in a dialog (OK) and sets its row back to what runs (gaps.md G66).
// Not: a pause that ends by itself (frame generation waiting for memory or the upscaler's first frame: "paused").
bool FallbackLasting(const Fallback& f);
// The catalog row a fallback's row name sets back ("framegen_cadence": FrameGen); RowKey::Count when it has none
// ("hdr", "present_mode": nothing in the menu chooses them).
RowKey FallbackRow(const std::string& row);
// The menu-file value of what runs, for the rows whose value follows from the fallback's text alone (Source, Output,
// HLX backend, Render resolution, Frame generation Off / dynamic): {true, value}; Output's "" is the 4K the PS5
// reports. {false, ""}: the caller decides (Upscaler, by its names) or it is not known.
std::pair<bool, std::string> FallbackRunningValue(const Fallback& f);

// ---- catalog helpers ----
const char* RowName(RowKey k);         // the catalog key ("render", ...)
// The rows whose menu key is in `keys` (comma-separated names, the run script's KYTY_ENV_FILE_KEYS): ImageSettings::env_set
// bits (gaps.md G21). nullptr or "": none.
unsigned EnvSetRows(const char* keys);
// A row the env file sets (bit in env_set) shows the env file's value, which wins at start, not the menu file's
// (gaps.md G62): `value` (the env var, getenv) when the row is env-set and it is not empty, else nullptr.
const char* EnvRowValue(unsigned env_set, RowKey k, const char* value);
const char* RowLabel(RowKey k);        // "Render resolution", ...
const char* RowGroup(RowKey k);        // "graphics", "display", "advanced"
const char* RowDescription(RowKey k);
int         OptionCount(RowKey k);
const char* OptionValue(RowKey k, int i);  // the menu-file value ("" past the end)
const char* OptionLabel(RowKey k, int i);
const char* OptionDescription(RowKey k, int i);
int         OptionIndex(RowKey k, const std::string& value); // -1: none
// A reason code as the hint text ("Needs Frame generation Off", "Needs 120 MiB more than this game leaves").
std::string ReasonText(const std::string& code);
const char* WhenText(When w);
const char* WhenKey(When w);
// The measured costs of an option on this title (and on others, marked), for the description pane; "" none.
std::string CostText(RowKey k, const char* value, const std::string& title_id);

// ---- values ----
Upscaler    UpscalerOf(const std::string& value); // menu-file value; anything else: Game
const char* UpscalerValue(Upscaler u);
FrameGen    FrameGenOf(const std::string& value);
int         SharpenOf(const std::string& value);  // "game" -1, "off" 0, "1".."10"; else -1
std::string SharpenValue(int s);
// KYTY_UPSCALER_SHARPNESS's value (game | off | 0.1 .. 1.0) as a sharpen step (-1 game, 0 off, 1..10).
int         SharpenFromUpscalerSharpness(const std::string& value);
// The Sharpening row's value at start: KYTY_SHARPEN when set, else the former keys as MigrateMenu moves them
// (KYTY_UPSCALER_SHARPNESS with a Kyty upscaler or alone, else KYTY_POSTFX_SHARPEN); -1 (Game) without any. nullptr: unset.
int         StartSharpen(const char* sharpen, const char* upscaler, const char* up_sharpness, const char* postfx);
// Where a Sharpening step goes (the log's "to", gaps.md G40): "game" (-1: none of Kyty's), "off" (0), "upscaler" (1-10
// with a Kyty upscaler: its own), "cas" (1-10 with the game's own: PostFX CAS at step * 10).
const char* SharpenTarget(int step, bool kyty_upscaler);
// KYTY_POSTFX_SHARPEN (0..100, steps of 10) as a sharpen step: 0 is Game (no CAS), else round(v / 10).
int         SharpenFromPostFx(int v);
int         PostFxSharpen(int sharpen); // the CAS strength (0..100) a sharpen step gives without a Kyty upscaler
// The render choice a former render preset (KYTY_UPSCALE_PRESET) comes to: its height at the 4K output, as a Scale step
// of the PS5 size where that is exact (PPSA38500: quality 100 %, performance 75 %), else Fixed. Default for an unknown one.
RenderResolution::Choice PresetChoice(const std::string& preset, int ps5_h, const std::vector<int>& scales);

// ---- the menu file ----
// The menu file's lines (KEY=value, in order) after the move to the image pipeline's keys (2026-12-18): KYTY_SHARPEN
// from KYTY_UPSCALER_SHARPNESS (with a Kyty upscaler chosen) or KYTY_POSTFX_SHARPEN (else, or when only it is set),
// KYTY_RENDER_RESOLUTION from KYTY_UPSCALE_PRESET when no render size is set, as a Scale step of the PS5 render height
// `ps5_h` (0: unknown, the preset line stays); the moved keys are dropped. Returns false (lines unchanged) when nothing
// is to move.
using MenuLines = std::vector<std::pair<std::string, std::string>>;
bool MigrateMenu(MenuLines* lines, int ps5_h);

// ---- memory ----
// The upscaler's footprint (MiB) at a render and output height from the measured table (fit: sized to the job; else
// the 4K layout); -1 for the game's own (nothing of Kyty's).
int UpscalerMiB(Upscaler u, int render_h, int output_h, bool fit);

// ---- text ----
// "Renders 1350p (75 %) → HLX FSR 4.1.2 Lite → 2160p · FG off · cap 60"
std::string StatusLine(const Plan& plan, const TitleCaps& caps, const ImageSettings& s, const DisplayState& disp);
// "Memory ███████░░░ upscaler +450 MiB · 310 MiB left in this game's budget" (`staged`: the staged choice too).
std::string MemoryLine(const Plan& now, const Plan* staged);
// The plan as JSON (the plan file, ~/.local/state/KytyPS5-Native/plan/<title>.json; Decky reads it).
std::string PlanJson(const Plan& plan, const TitleCaps& caps, const ImageSettings& s, const DisplayState& disp, long long written);

} // namespace ImagePipeline
