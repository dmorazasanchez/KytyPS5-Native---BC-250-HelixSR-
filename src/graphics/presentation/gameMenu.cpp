#include "graphics/presentation/gameMenu.h"
#include "common/liveFlags.h"
#include "graphics/presentation/launcherMenu.h"
#include "graphics/presentation/menuLanguage.h"
#include "graphics/presentation/menuPause.h"
#include "graphics/presentation/menuUserName.h"
#include "graphics/presentation/linkStatus.h"
#include "graphics/presentation/menuVr.h"

#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/picture/control/cadenceSwitches.h"
#include "graphics/picture/control/fallbackStore.h"
#include "graphics/picture/control/frameRateCap.h"
#include "graphics/picture/control/imageOptions.h"
#include "graphics/picture/control/imageOptionsCatalog.h"
#include "graphics/picture/control/menuFile.h"
#include "graphics/picture/control/optionCosts.h"
#include "graphics/picture/control/planFile.h"
#include "graphics/picture/control/stagedRows.h"
#include "graphics/picture/control/statusLine.h"
#include "graphics/picture/control/switches.h"
#include "graphics/picture/control/upscalerStatus.h"
#include "graphics/picture/upscale/upscalers.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/tvOnly.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/presentation/deckyBundle.h"
#include "graphics/presentation/makoModel.h"
#include "graphics/presentation/exitVideo.h"
#include "loader/gamePatch.h"
#include "loader/graphicsSettings.h"
#include "graphics/presentation/menuEveryGame.h"
#include "graphics/presentation/vrInput.h"
#include "libs/audioHeadphones.h"
#include "libs/audioTap.h"
#include "libs/hdrCalibrationStore.h"
#include "loader/padGlyphs.h"
#include "loader/pssrUnlockFile.h"
#include "loader/liveRenderScale.h"
#include "loader/renderResolution.h"
#include "loader/renderDrsBounds.h"
#include "loader/renderFixedTier.h"
#include "loader/renderModeTable.h"
#include "loader/renderStepTable.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"
#include "loader/timeStep.h"
#include "graphics/presentation/performanceOverlay.h"
#include "graphics/presentation/postFx.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window/hostInput.h"
#include "graphics/presentation/vrr.h"
#include "graphics/picture/control/makoSwitches.h"
#include "graphics/picture/control/makoVariant.h"
#include "common/emulatorConfig.h"
#include "libs/controller.h"
#include "libs/padProfiles.h"
#include "libs/padShaping.h"
#include "libs/steamGripHaptics.h"
#include "libs/trophyList.h"
#include "stb_image.h"
#include "imgui.h"
#include "imgui_internal.h" // (ImGui::RegisterUserTexture, for the trophy icons)

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include <thread>
#include <pthread.h>

// "v<version> · <commit> · built <time>" for the Main page (src/buildTime.cpp, linked into kyty_emulator only). This weak
// default (empty: no line) is what the test programs, which do not link that file, get.
__attribute__((weak)) const char* KytyBuildInfo() {
	return "";
}

namespace Libs::Graphics {

namespace {
namespace MakoVariant = Picture::Control::MakoVariant;

enum class Page : uint8_t { Closed, Main, Pad, PadMapping, ConfirmExit, ConfirmRestart,
                            ConfirmKeep, ConfirmLeave, // menu V2's keep / revert and leave-page prompts
                            Settings,                  // menu V2: the tabbed settings (MenuState::tab)
                            AskRestart,              // menu V2: "Restart now to apply?" (V2AskRestart)
                            Trophies,                  // menu V2: the Trophies page (V2TrophyRows)
                            PadPick,                   // menu V2: the button picker of a mapping row (V2PickRows)
                            DeckyAsk,                  // menu V2: install / restore the Decky plugin, now or after the game
                            MakoAsk,                   // menu V2: MAKO FG's model: its licence, then the download (V2MakoAsk)
                            MakoProgramAsk,            // menu V2: MAKO FG's own program: its terms, then the download
                            FallbackAsk,               // menu V2: a lasting fallback, set back to what runs (FallbackNoticeTick)
                            HdrAdjust,                 // menu V2: the Adjust HDR page (V2HdrRows)
                            PadJoin };                 // menu V2: the PS button of a pad without a player (V2PadJoin)

// The In-game tab (loader/graphicsSettings.h): one row per setting, then these.
enum GraphicsAction : int { GfxApply, GfxSave, GfxRestore, GfxActionCount };
// The Controllers tab: one row per pad, then the keyboard.
constexpr int kPadRowsMax = 8;
struct PadRows {
	std::array<Libs::Controller::PadEntry, kPadRowsMax> pads {};
	int                                                n = 0;
	[[nodiscard]] int Keyboard() const { return n; }
};
PadRows ReadPadRows() {
	PadRows rows;
	rows.n = Libs::Controller::PadList(rows.pads.data(), kPadRowsMax);
	return rows;
}
// Render resolution (Game / Scale / Fixed and its value): a title with a backend for it (PPSA38500's live render scale,
// or a mapped dynamic-resolution table), live where the backend can, kept in the menu file. And HLX's backend.
enum UpscalingItem : int { UpItemRenderMode, UpItemRenderValue, UpItemRenderFloor, UpItemHlxBackend };
// The Exit and Restart confirm pages: the action, Cancel.
enum ConfirmItem : int { ConfirmExitGame, ConfirmCancel };
// The prompt on leaving a page with staged rows.
enum LeaveItem : int { LeaveApply, LeaveDiscard, LeaveCancel, LeaveItemCount };
// The Picture tab (post-processing, presentation/postFx.h): the values in PostFx::Value's order.
enum PictureItem : int { PicSharpen, PicDeband, PicSaturation, PicVibrance, PicContrast, PicGamma, PicBrightness, PicLut };
static_assert(PicLut == static_cast<int>(PostFx::Value::LutMix) && PicLut + 1 == static_cast<int>(PostFx::Value::Count));

struct MenuState {
	Page page      = Page::Closed;
	int  selected  = 0;
	int  pad       = -1;    // Pad, PadMapping and PadJoin pages: the pad's SDL joystick id
	bool all_games = false; // Pad and PadMapping pages: the layer for every game instead of this game's
	int  tab       = 0;     // menu V2: the Settings page's tab (V2Tab), kept on its Pad and PadMapping pages
	int  source    = -1;    // PadPick: the mapping row's index into Profiles::kSources
	int  ret       = 0;     // PadPick: the mapping page's focused row to go back to
	int  what      = 0;     // DeckyAsk: 0 install the shipped plugin, 1 restore the backup
};

std::mutex            g_mutex;
MenuState             g_state;
std::atomic<bool>     g_open {false};
std::atomic<uint64_t> g_revision {0};
std::atomic<bool>     g_plan_dirty {false}; // the plan file: write at the next overlay frame (PlanFileTick)
std::string g_cheat_message;

// Window thread only: Share and Options held, for the combination.
bool g_back_down  = false;
bool g_start_down = false;

std::atomic<int>  g_pad_sync {0};         // menu V2: 1 the menu opened, 2 it closed (TakeGameMenuPadSync)
std::atomic<bool> g_save_pending {false}; // menu V2: a menu-file change waits for the menu to close
void SaveMenuChoiceNow();
void HoldStop();

MenuState GetState() {
	std::scoped_lock lock(g_mutex);
	return g_state;
}

void SetState(MenuState state) {
	bool was_open = false;
	{
		std::scoped_lock lock(g_mutex);
		was_open = g_state.page != Page::Closed;
		g_state  = state;
		if ((state.page != Page::Closed) != was_open) {
			// Here and not at the next event (TakeGameMenuPadSync): a dialog that opens by itself has none, and without this none would come,
			// for the headset's controllers give events only while they are held.
			Libs::Controller::HoldHeadsetPads(1u, !was_open);
		}
		g_cheat_message.clear(); // (what a patch row answered: gone with the next move, the row's own text is back)
	}
	const bool open = state.page != Page::Closed;
	g_open.store(open, std::memory_order_release);
	if (open != was_open) {
		g_pad_sync.store(open ? 1 : 2, std::memory_order_release);
		if (!open) {
			HoldStop();
			if (g_save_pending.exchange(false)) {
				SaveMenuChoiceNow();
			}
		}
	}
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

// ---- Render and output resolution for the next start (per game, the menu file) ----
// The run script (kytyps5-run.sh) passes what this title offers: KYTY_MENU_RENDER_PRESETS (presets it has render
// patches for, or the title-defaults' checked list), KYTY_MENU_OUTPUT_HLX (HLX's output heights) and
// KYTY_MENU_OUTPUT_GAME (heights the title was checked at with its own upscaler, told through VideoOutGetOutputStatus).
// A title whose dynamic-resolution table is mapped takes every Kyty preset. The first choice is always the game's own
// size (no line in the menu file: as on a PS5); nothing lower is chosen unless the player picks it.
constexpr const char* kPresetKeys[] = {"dynamic", "dlaa", "ultra_quality", "quality", "balanced", "performance", "ultra_performance"};
static_assert(std::size(kPresetKeys) == static_cast<size_t>(NativeUpscaler::Preset::Custom));

struct NextStart {
	bool        loaded = false;
	std::string preset; // KYTY_UPSCALE_PRESET line ("" none: the game's own size)
	std::string output; // KYTY_UPSCALE_OUTPUT ("": the 4K the PS5 reports)
	bool        output_line = false; // the player has chosen it: its line stays, for 4K too, which else gives way to the title's default
	std::string output_start; // without a line: the start's KYTY_UPSCALE_OUTPUT (title-defaults or env file), shown as the choice
	std::string hlx_backend; // KYTY_HLX_BACKEND line ("" none: the env file's, else D3D12)
	std::string render; // KYTY_RENDER_RESOLUTION line ("" none: the title default; loader/renderResolution.h)
	// The image pipeline's next-start rows (menu V2, picture/control/imageOptions.h); "" none: the env file's or Kyty's default.
	std::string source;     // KYTY_IMAGE_SOURCE: standard | pssr
	std::string framegen;   // KYTY_FRAMEGEN for the next start (MAKO FG chosen without it at start, or FSR 3 with it)
	std::array<std::string, 4> framegen_rows; // kFrameGenKeys: MAKO FG's variant and HUD mask, the pacing's two
	std::string upscaler;   // KYTY_UPSCALER where the row is a next-start one (a PSSR route alone); not read from the file
};
using Picture::Control::kFrameGenFormerKeys;
using Picture::Control::kFrameGenKeys;
// This start's value; null without one.
const char* FrameGenStart(int i) {
	for (const char* name: {kFrameGenKeys[i], kFrameGenFormerKeys[i]}) {
		if (const char* e = name[0] != '\0' ? std::getenv(name) : nullptr; e != nullptr && e[0] != '\0') return e;
	}
	return nullptr;
}
std::mutex g_next_mutex;
NextStart  g_next;
NextStart  g_next0; // what this start began with: the menu file's choices, else the start's own values (menu V2's restart count)

// The start's KYTY_UPSCALE_OUTPUT as an Output row height ("2560x1440" counts as 1440), else 0.
int StartOutputHeight() {
	const char* e = std::getenv("KYTY_UPSCALE_OUTPUT");
	const char* x = e != nullptr ? std::strrchr(e, 'x') : nullptr;
	const int   h = e != nullptr ? std::atoi(x != nullptr ? x + 1 : e) : 0;
	return RenderResolution::ReducedOutput(h);
}
// This start told the title of a 1080p screen, for its own upscaler (the run script).
bool ScreenOf1080() {
	const char* told = std::getenv("KYTY_VIDEO_OUT_RESOLUTION");
	return StartOutputHeight() == 1080 && told != nullptr && told[0] != '\0';
}

// Window thread; the menu file's player choices, read once.
NextStart NextStartChoice() {
	std::scoped_lock lock(g_next_mutex);
	if (!g_next.loaded) {
		g_next.loaded = true;
		const char* path = std::getenv("KYTY_MENU_SETTINGS");
		if (FILE* f = path != nullptr && path[0] != '\0' ? std::fopen(path, "r") : nullptr) {
			char                       line[256];
			std::array<std::string, 4> former;
			while (std::fgets(line, sizeof(line), f) != nullptr) {
				std::string l(line);
				while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
				if (l.rfind("KYTY_UPSCALE_PRESET=", 0) == 0) g_next.preset = l.substr(20);
				if (l.rfind("KYTY_UPSCALE_OUTPUT=", 0) == 0) g_next.output = l.substr(20);
				if (l.rfind("KYTY_HLX_BACKEND=", 0) == 0) g_next.hlx_backend = l.substr(17);
				if (l.rfind("KYTY_RENDER_RESOLUTION=", 0) == 0) g_next.render = l.substr(23);
				if (l.rfind("KYTY_IMAGE_SOURCE=", 0) == 0) g_next.source = l.substr(18);
				for (int i = 0; i < 4; i++) {
					const std::string k = std::string(kFrameGenKeys[i]) + "=";
					if (l.rfind(k, 0) == 0) g_next.framegen_rows[i] = l.substr(k.size());
					const std::string f = std::string(kFrameGenFormerKeys[i]) + "=";
					if (f.size() > 1 && l.rfind(f, 0) == 0) former[static_cast<size_t>(i)] = l.substr(f.size());
				}
				// (a menu file from before the variant row: its runtime line; the next save writes the variant instead)
				if (l == "KYTY_MAKO_FG_MOTION=game" && g_next.framegen_rows[0].empty()) g_next.framegen_rows[0] = "game";
				if (l == "KYTY_MAKO_FG_RUNTIME=host" && (g_next.framegen_rows[0].empty() || g_next.framegen_rows[0] == "game")) g_next.framegen_rows[0] = "program";
			}
			std::fclose(f);
			for (size_t i = 0; i < former.size(); i++) {
				if (g_next.framegen_rows[i].empty()) g_next.framegen_rows[i] = former[i];
			}
		}
		g_next.output_line = !g_next.output.empty();
		if (g_next.output == "2160" || g_next.output == "2160p") g_next.output.clear();
		// No line: the output this start runs at (title-defaults' upscale_output with a Kyty upscaler, or the env file's)
		// is what the Output row, the status line and the plan show, and what the next start keeps (gaps.md G41).
		if (const int h = StartOutputHeight(); !g_next.output_line && h > 0) g_next.output = g_next.output_start = std::to_string(h);
		g_next0 = g_next;
		// Without a line: what this start used, so a choice there and back is no change (NextStartChanges)
		const auto start = [](std::string& v, const char* key, const char* unset) {
			if (!v.empty()) return;
			const char* e = std::getenv(key);
			v             = e != nullptr && e[0] != '\0' ? e : unset;
		};
		start(g_next0.hlx_backend, "KYTY_HLX_BACKEND", "d3d12");
		for (int i = 1; i < 4; i++) {
			const char* e = FrameGenStart(i);
			if (g_next0.framegen_rows[i].empty()) g_next0.framegen_rows[i] = e != nullptr ? e : "1";
		}
	}
	return g_next;
}

std::vector<std::string> SplitList(const char* v) {
	std::vector<std::string> out;
	std::string              cur;
	for (const char* c = v != nullptr ? v : ""; ; c++) {
		if (*c == ',' || *c == '\0') {
			if (!cur.empty()) out.push_back(cur);
			cur.clear();
			if (*c == '\0') break;
		} else {
			cur += *c;
		}
	}
	return out;
}

// The preset in effect without a player's line (KYTY_MENU_RENDER_DEFAULT: the title-defaults' preset where it applies,
// e.g. Ghost of Yotei's quality); "" none, the game's own size.
std::string RenderDefault() {
	const char* v = std::getenv("KYTY_MENU_RENDER_DEFAULT");
	return v != nullptr ? v : "";
}

// "" first (no line: the title default, else the game's own size), then the presets this title offers. A mapped
// dynamic-resolution table also takes "dynamic" (the game's own resolution changes, as on a PS5) when a title default
// would otherwise fix it.
std::vector<std::string> RenderChoices() {
	std::vector<std::string> out {""};
	if (NativeUpscaler::RenderTableMapped()) {
		if (!RenderDefault().empty() && RenderDefault() != "dynamic") out.push_back("dynamic");
		out.insert(out.end(), std::begin(kPresetKeys) + 1, std::end(kPresetKeys));
	} else {
		for (const auto& p: SplitList(std::getenv("KYTY_MENU_RENDER_PRESETS"))) {
			if (std::find(std::begin(kPresetKeys) + 1, std::end(kPresetKeys), p) != std::end(kPresetKeys)) out.push_back(p);
		}
	}
	return out;
}

// A render preset's height at the 4K output (catalog preset_heights; 0: none, dynamic or not a preset).
int PresetHeightOf(const std::string& p) {
	for (const auto& ph: Picture::Control::Catalog::kPresetHeights) {
		if (p == ph.preset) return ph.height;
	}
	return 0;
}

std::string RenderChoiceName(const std::string& p) {
	if (p.empty()) {
		const std::string d = RenderDefault();
		return d.empty() || d == "dynamic" ? std::string("Game default") : "Title default (" + RenderChoiceName(d) + ")";
	}
	if (p == "dynamic") return "Dynamic (as on PS5)";
	for (int i = 1; i < static_cast<int>(std::size(kPresetKeys)); i++) {
		if (p == kPresetKeys[i]) return NativeUpscaler::PresetName(static_cast<NativeUpscaler::Preset>(i));
	}
	return p;
}

// ---- Render resolution: Game / Scale / Fixed (loader/renderResolution.h), one choice per game in the menu file ----
// KYTY_RENDER_RESOLUTION. Backends:
// - PPSA38500 01.002.001 with KYTY_LIVE_RENDER_SCALE (loader/liveRenderScale.h), its own TAA: live, through the title's own
//   graphics reset (a short pause). Scale is a percent of the scale the game started with (its own: 2560 x 1440 at the
//   4K output, as on a PS5), Fixed a height at the output; both up to what its render memory plan takes (2560 x 1440
//   at 4K: 728 MiB asserts above it; the ultra-quality preset's patch raises it). It has no graphics modes that change
//   it. The same with HLX and FSR 3.1.4 (Kyty), live (RrWhich).
// - A mapped dynamic-resolution table (a title profile's render sizes): the level override (picture/run/choices.cpp). Scale is a percent of
//   the best level the game's current graphics mode allows, Fixed a height; both upper limits (the mode can clamp
//   them). Live with the game's own FSR3 at the 4K output; with HLX or FSR 3.1.4 (Kyty) for the next start: a level change
//   restarts their helper, which sizes its textures and network for the render size.
// - Wolverine 01.001.005 (loader/renderStepTable.h): the game's own fixed path holds a step of its resolution table
//   against its DRS. Live with any upscaler. Scale is a percent of the current graphics mode's best step, Fixed a height
//   of that mode's steps (the rows offer the heights the mode reaches); a change of mode is followed. Another version
//   of the game: the rows say they are not available.
// - Demon's Souls 01.007.000 and Gran Turismo 7 01.710.000 (loader/renderModeTable.h): the render size is written at
//   start (next start here). Demon's Souls: Scale is a percent of the Performance mode's 1440p (Cinematic keeps native
//   4K), Fixed a height in both modes. GT7: Scale of its 2160p, Fixed up to 2160p.
// - Saros 01.005.002 (loader/renderDrsBounds.h): Unreal Engine's dynamic-resolution bounds, live (the game's
//   900..1296p). Scale and Fixed set the upper bound (an upper limit: the engine's heuristic can render less); a third
//   row, Lowest, sets the lower bound (",min:<H>" in the value; the game's 900p, capped at the upper bound, without it).
// - Astro Bot 01.019.000 (loader/renderFixedTier.h): the game's own Fixed Resolution setting holds one of its tiers
//   (2160, 1872, 1368p), live; the heights between them resize tier 3 at start (next start here). No Scale (the game's
//   own size is a range that changes with the scene).
// No line (the title default) shows as what it is: the game's own size for PPSA38500 and Wolverine, Ghost of Yotei's
// title-default preset as a Fixed height. A title with no backend has no such rows.
namespace RR = RenderResolution;
enum class RrBackend : uint8_t { None, Live, Table, Step, Mode, Bounds, Tier };
void SaveMenuChoice();

// ---- menu V2: Apply rows (menu-design.md, section 3) ----
// The Upscaler, Frame generation and a live Render resolution are staged: Left / Right change the staged value only,
// nothing in the running game. Apply (Square / Space, or Apply on the leave prompt) applies them together, one upscaler
// restart instead of one per press, then asks to keep them: Keep, or Revert, which also comes after 15 s without an
// answer (a broken picture fixes itself). Written by the window thread, read by the draw: g_stage_mutex.
using Staged = Picture::Control::StagedRows;
struct KeepState { // what Revert puts back
	bool                         active = false;
	Staged                       before;       // the rows that were applied, as they were
	std::string                  variant_line; // g_next.framegen_rows[0] before the Apply
	std::string                  render_line;  // g_next.render before it
	std::string                  output;       // g_next.output before it, and
	bool                         output_line = false; // whether it had a line
	unsigned                     user_set = 0; // g_user_set before it
	unsigned                     fb_over  = 0; // g_fb_over before it
	uint64_t                     deadline_ns = 0;
	MenuState                    after {}; // where Keep or Revert goes
};
std::mutex g_stage_mutex;
Staged     g_staged;
KeepState  g_keep;
std::vector<std::string> g_fallback_again; // fallback notices whose key starts with one of these are told again: the player has asked for it again
MenuState  g_leave_back {}, g_leave_to {}; // the leave prompt's Cancel and Apply / Discard (window thread)
// menu V2: the upscaler and frame generation lines are written only once the player changed them here (or the
// menu file had them already), so a value from the env file or the title defaults is not pinned in the menu file.
enum : unsigned { kUserUpscaler = 1u, kUserFrameGen = 2u };
std::atomic<unsigned> g_user_set {0};
std::atomic<unsigned> g_fb_over {0}; // bit (1 << RowKey): a row applied since the start, whose start fallback is over (FallbacksNow)

Staged StagedNow() {
	std::scoped_lock lock(g_stage_mutex);
	return g_staged;
}

// PPSA38500's live render scale with every upscaler (it was the game's own TAA only, as not yet checked with HLX). The
// scale goes through the game's own setter and graphics reset, so whatever runs after the TAA pass gets the new size
// with the next frame: HLX DLSS re-creates its feature for a new size (hlx_dlss_ngx.h Ensure), HLX FSR 4 and FSR 3.1
// (Kyty) are created for 3840 x 2160 and take any size below it per dispatch (hlx_server.cpp). The render preset row
// (next start) is gone for PPSA38500 with it: Game is the size the game started with, its render preset patch's when one
// was applied.
RrBackend RrWhich() {
	if (Loader::LiveRenderScale::Active()) return RrBackend::Live;
	if (Loader::RenderStepTable::State().status != 0) return RrBackend::Step;
	if (Loader::RenderModeTable::State().status != 0) return RrBackend::Mode;
	if (Loader::RenderDrsBounds::State().status != 0) return RrBackend::Bounds;
	if (Loader::RenderFixedTier::State().status != 0) return RrBackend::Tier;
	return NativeUpscaler::RenderTableMapped() ? RrBackend::Table : RrBackend::None;
}

bool TableAt4k() {
	const auto o = NativeUpscaler::OutputSize();
	return o.first == 3840 && o.second == 2160;
}

bool RrLive(RrBackend b) {
	return (b == RrBackend::Live && Loader::LiveRenderScale::Changes()) || (b == RrBackend::Mode && Loader::RenderModeTable::State().live) || b == RrBackend::Step || b == RrBackend::Bounds ||
	       (b == RrBackend::Tier && Loader::RenderFixedTier::State().plan_h == 0) ||
	       (b == RrBackend::Table && TableAt4k());
}

// What a backend offers now, and what a choice comes to.
struct RrView {
	RrBackend        backend = RrBackend::None;
	bool             live = false, drs = false, hlx = false;
	std::vector<int> scales, heights; // the offered steps, largest first
	int              output_h = 2160, target_h = 2160;
	int              ps5_h    = 0; // the game's own size (PPSA38500), the mode's best (a table, once seen); 0 unknown
	double           game = 0, max = 0; // PPSA38500: the setter's scale at start, the memory plan's limit
	int              best = -1, top = 0; // a table: the mode's best level (-1 unknown), the target's top level
	bool             unavailable = false; // Wolverine / Demon's Souls of another version: the rows say so
	bool             mode_known  = false; // Wolverine: the game's graphics mode was read
	RR::StepMode     steps;               // Wolverine: the current mode's step range
	int              now_h = 0;           // the render height now (0 unknown)
	int              patched_h = 0;       // Astro Bot: tier 3 resized to this height at this start (0: not)
	int              plan_h    = 0;       // Tier: the size this start's plan fixes (0: no plan)
};

// PPSA38500's output height: the render height over the scale that made it (1440 / 0.6667 = 2160). Not
// NativeUpscaler::OutputSize(): with the game's own TAA that is the TAA's output, i.e. the render size itself, and every
// height on the rows came out scaled twice (the box, 2026-12-12: "PS5 renders 960p", Fixed 720p rendered 1200p). Read
// only while no change is being applied (Scale() is the one asked for, RenderSize() the one in use); the last good
// value is kept meanwhile.
int Ppsa38500OutputHeight() {
	namespace Live = Loader::LiveRenderScale;
	static std::atomic<int> last {0};
	const auto  r = Live::RenderSize();
	const float s = Live::Scale();
	if (!Live::Busy() && r.second != 0 && s > 0.0f) last = static_cast<int>(std::lround(r.second / static_cast<double>(s)));
	const int h = last;
	return h > 0 ? h : 2160;
}

RrView RrViewNow() {
	namespace Live = Loader::LiveRenderScale;
	RrView v;
	v.backend = RrWhich();
	v.live    = RrLive(v.backend);
	if (v.backend == RrBackend::Live) {
		v.output_h = v.target_h = Ppsa38500OutputHeight();
		const char* patch = std::getenv("KYTY_RENDER_PRESET_PATCH"); // (a Kyty upscaler's startup preset: G61)
		v.game     = RR::BaseScale(Live::GameScale(), Live::Ps5Scale(), patch != nullptr && *patch != '\0');
		v.max      = Live::MaxScale();
		v.ps5_h    = RR::HeightOf(Live::Ps5Scale(), v.output_h);
		v.scales   = RR::ScaleSteps(RR::MaxPercent(v.game, v.max));
		v.heights  = RR::FixedHeights(RR::HeightOf(v.max, v.output_h));
		v.now_h    = static_cast<int>(Live::RenderSize().second);
	} else if (v.backend == RrBackend::Table) {
		const auto s = NativeUpscaler::CurrentSettings();
		v.drs        = true;
		v.hlx        = s.upscaler != NativeUpscaler::UpscalerKind::Game;
		v.target_h   = v.hlx && RenderResolution::ReducedOutput(s.output_h) != 0 ? s.output_h : 2160;
		v.top        = (2160 - v.target_h) / 72;
		v.ps5_h      = NativeUpscaler::RenderResolutionState().mode_best_h;
		v.best       = v.ps5_h > 0 ? RR::LevelForHeight(v.ps5_h) : -1;
		v.scales     = RR::ScaleSteps(100); // the mode's best is the top
		v.heights    = RR::FixedHeights(v.target_h);
	} else if (v.backend == RrBackend::Step) {
		const auto i  = Loader::RenderStepTable::State();
		v.unavailable = i.status != 1;
		v.mode_known  = i.ready;
		// Before the game has set its mode: every step it has (both modes' together: sel 0's 0..8).
		v.steps   = i.ready ? RR::StepMode {i.base, i.count, i.offset} : RR::StepMode {0, RR::kStepCount, 0};
		v.scales  = RR::ScaleSteps(100); // the mode's best step is the top
		v.heights = RR::StepHeightsOf(v.steps);
		v.ps5_h   = i.ready ? RR::StepHeight(i.base) : 0;
		v.now_h   = RR::StepHeight(i.step);
	} else if (v.backend == RrBackend::Mode) {
		const auto i  = Loader::RenderModeTable::State();
		v.unavailable = i.status != 1;
		v.scales      = RR::ScaleSteps(i.max_scale);
		v.heights     = RR::FixedHeights(i.max_h);
		v.ps5_h       = i.base_h;
		v.now_h       = i.height > 0 ? i.height : i.base_h; // (Demon's Souls: the Performance mode's, as started)
	} else if (v.backend == RrBackend::Bounds) {
		const auto i  = Loader::RenderDrsBounds::State();
		v.unavailable = i.status != 1;
		v.drs         = true;
		v.scales      = RR::ScaleSteps(static_cast<int>(std::floor(100.0 * 100.0 / i.game_max + 0.5))); // up to the 2160p output
		v.heights     = RR::FixedHeights(2160);
		v.ps5_h       = static_cast<int>(std::lround(2160.0 * i.game_max / 100.0)); // PPSA07631 1296, PPSA10112 2160
		v.now_h       = i.max > 0 ? static_cast<int>(std::lround(i.output_h * i.max / 100.0)) : 0;      // the upper bound now (percent of the upscale target)
	} else if (v.backend == RrBackend::Tier) {
		const auto i  = Loader::RenderFixedTier::State();
		v.unavailable = i.status != 1;
		v.heights     = std::vector<int>(std::begin(RR::kTierOffered), std::end(RR::kTierOffered)); // (no Scale: v.scales empty)
		v.ps5_h       = 1368; // the PS5's gameplay cap (tier 2)
		v.patched_h   = i.patched_h;
		v.now_h       = RR::TierHeight(i.tier, i.patched_h);
		if (v.plan_h = i.plan_h; v.plan_h > 0) { // the next start's choices: the sizes there are plans for
			v.now_h = v.plan_h;
			v.heights.clear();
			for (const auto& p: Picture::Control::Catalog::kPresetHeights) v.heights.push_back(p.height);
		}
	}
	return v;
}

// The choice the rows show: the menu file's line, else the title default as what it is.
struct RrShown {
	RR::Choice c;
	bool       title_default = false;
};
// Without a line: what this start renders at.
RrShown RrDefaultChoice(const RrView& v) {
	RrShown s;
	s.title_default = true;
	s.c.kind        = RR::Kind::Game;
	if (v.backend == RrBackend::Live) { // a Kyty upscaler's startup preset (title-defaults', or the player's own file's)
		const char* patch  = std::getenv("KYTY_RENDER_PRESET_PATCH");
		const char* preset = std::getenv("KYTY_UPSCALE_PRESET");
		const int   h      = patch != nullptr && patch[0] != '\0' && preset != nullptr ? PresetHeightOf(preset) : 0;
		if (h > 0 && h != v.ps5_h) {
			const char* player = std::getenv("KYTY_RENDER_PRESET_PLAYER");
			s.c                = Picture::Control::PresetChoice(preset, v.ps5_h, v.scales);
			s.title_default    = player == nullptr || std::strcmp(player, "1") != 0;
		}
		return s;
	}
	if (v.plan_h > 0) {
		const char* player = std::getenv("KYTY_RENDER_PRESET_PLAYER");
		s.c                = {RR::Kind::Fixed, v.plan_h};
		s.title_default    = player == nullptr || std::strcmp(player, "1") != 0;
		return s;
	}
	const std::string d = RenderDefault(); // Ghost of Yotei's title-default preset (KYTY_MENU_RENDER_DEFAULT)
	for (int i = 1; v.backend == RrBackend::Table && i < static_cast<int>(std::size(kPresetKeys)); i++) {
		if (d == kPresetKeys[i]) {
			const int level = NativeUpscaler::PresetLevel(static_cast<NativeUpscaler::Preset>(i));
			if (level >= 0) s.c = {RR::Kind::Fixed, RR::LevelHeight(level)};
		}
	}
	return s;
}
RrShown RrShownChoice(const RrView& v) {
	RrShown s;
	s.c = RR::Parse(NextStartChoice().render.c_str());
	return s.c.kind != RR::Kind::Default ? s : RrDefaultChoice(v);
}

// What the rows show: menu V2's staged choice while there is one, else RrShownChoice.
RrShown RrDisplayChoice(const RrView& v) {
	if (const Staged st = StagedNow(); st.rr) {
		RrShown s;
		s.c = st.render;
		return s;
	}
	return RrShownChoice(v);
}

// The render height a choice comes to (0: not known yet: Scale before the mode's best size was seen).
int RrHeight(const RrView& v, const RR::Choice& c) {
	if (v.backend == RrBackend::Live) return RR::HeightOf(RR::ScaleFor(c, v.game, v.max, v.output_h), v.output_h);
	if (v.backend == RrBackend::Step) return v.mode_known || c.kind == RR::Kind::Fixed ? RR::StepHeight(RR::StepFor(c, v.steps)) : 0;
	if (v.backend == RrBackend::Mode) return RR::ModeTableHeight(c, v.ps5_h);
	if (v.backend == RrBackend::Tier) return c.kind == RR::Kind::Fixed ? c.value : 0;
	if (v.backend == RrBackend::Bounds) {
		const auto bi = Loader::RenderDrsBounds::State();
		const auto b  = Loader::RenderDrsBounds::BoundsFor(static_cast<int>(c.kind), c.value, false, 0, bi.game_min, bi.game_max);
		return b.max > 0 ? static_cast<int>(std::lround(2160.0 * b.max / 100.0)) : 0;
	}
	if (v.backend != RrBackend::Table || c.kind == RR::Kind::Game || c.kind == RR::Kind::Default) return 0;
	if (c.kind == RR::Kind::Scale && v.best < 0) return 0;
	return RR::LevelHeight(RR::LevelFor(c, v.best, v.top));
}

// The Lowest row (a DRS backend that sets the lower bound too: Saros). The upper limit's height a choice comes to (Game:
// the game's own), the game's own lower limit, the floors offered under the upper limit (largest first), and the lower
// limit a choice comes to (its floor, else the game's; never above the upper limit).
int RrCeilingHeight(const RrView& v, const RR::Choice& c) {
	const int h = RrHeight(v, c);
	return h > 0 ? h : v.ps5_h;
}
int RrGameFloorHeight() {
	return static_cast<int>(std::lround(2160.0 * Loader::RenderDrsBounds::State().game_min / 100.0)); // PPSA07631 900, PPSA10112 1296
}
std::vector<int> RrFloorHeights(const RrView& v, const RR::Choice& c) {
	return RR::Upto(RR::kFloorHeights, std::size(RR::kFloorHeights), RrCeilingHeight(v, c));
}
int RrFloorHeight(const RrView& v, const RR::Choice& c) {
	return std::min(c.floor > 0 ? c.floor : RrGameFloorHeight(), RrCeilingHeight(v, c));
}
std::string RrFloorText(const RrView& v, const RrShown& s) {
	const int h = RrFloorHeight(v, s.c);
	std::string t = std::to_string(h) + "p";
	if (h == RrCeilingHeight(v, s.c) && (s.c.floor == 0 || s.c.floor > h)) {
		t += " \xc2\xb7 the upper limit";
	} else if (s.c.floor == 0) {
		t += " (PS5)";
	}
	return "< " + t + " >";
}

std::string RrValueText(const RrView& v, const RrShown& s) {
	if (v.unavailable) return "Not available for this version";
	const int h = RrHeight(v, s.c);
	std::string t;
	if (h == 0) {
		t = std::to_string(s.c.value) + " % of the PS5 size";
	} else {
		t = RR::ValueLabel(s.c, h, v.drs, v.ps5_h, v.hlx ? RR::DlssName(h, v.target_h) : nullptr);
	}
	if (v.backend == RrBackend::Step && s.c.kind == RR::Kind::Scale && s.c.value > 100) t += " \xc2\xb7 the most this mode allows";
	if (v.backend == RrBackend::Tier && s.c.kind == RR::Kind::Fixed && (v.plan_h > 0 ? s.c.value != v.plan_h : RR::TierNow(s.c.value, v.patched_h) < 0)) t += " \xc2\xb7 next start";
	if (s.title_default) t += " \xc2\xb7 this game's default";
	return "< " + t + " >";
}

std::string RrStatus(const RrView& v) {
	namespace Live = Loader::LiveRenderScale;
	if (v.unavailable) return ""; // (the row says it)
	if (v.backend == RrBackend::Live) {
		std::string st = RR::StatusLine("", v.ps5_h, false, 0, 0, static_cast<int>(Live::RenderSize().second));
		return Live::Busy() ? st + " \xc2\xb7 changing" : st;
	}
	if (v.backend == RrBackend::Tier) {
		if (!Loader::RenderFixedTier::State().ready) return "Waiting for the game's settings";
		return RR::StatusLine("", v.ps5_h, true, 0, 0, v.now_h);
	}
	if (v.backend == RrBackend::Bounds) { // (the limits in use: the header and the Lowest row)
		const auto i = Loader::RenderDrsBounds::State();
		if (!i.ready) return "Waiting for the game's resolution settings";
		return RR::StatusLine("", v.ps5_h, true, static_cast<int>(std::lround(2160.0 * i.game_min / 100.0)), v.ps5_h, 0);
	}
	if (v.backend == RrBackend::Mode) { // at start only: what this start renders
		const auto i   = Loader::RenderModeTable::State();
		const bool gt7 = i.game == Loader::RenderModeTable::Game::Gt7;
		if (i.height == 0) {
			return gt7 ? "Running now: 3840x2160, as on a PS5"
			           : "Running now: 2560x1440 in the Performance mode, 3840x2160 in the Cinematic mode, as on a PS5";
		}
		return "Running now: " + std::to_string(i.width) + "x" + std::to_string(i.height) +
		       (gt7 ? "" : i.every_mode ? " in the Performance and Cinematic modes" : " in the Performance mode, 3840x2160 in the Cinematic mode");
	}
	if (v.backend == RrBackend::Step) { // the mode's range: the game's DRS moves inside it, a choice holds one step
		if (!v.mode_known) return "Waiting for the game's graphics mode";
		return RR::StatusLine("", v.ps5_h, true, RR::StepHeight(RR::StepBottom(v.steps)), v.ps5_h, v.now_h);
	}
	const auto i  = NativeUpscaler::RenderResolutionState();
	std::string st = RR::StatusLine("", i.mode_best_h, true, i.game_lo_h, i.game_hi_h, i.now_h);
	if (i.probing) st += std::string(st.empty() ? "" : " \xc2\xb7 ") + "finding the PS5 size of this mode";
	return st;
}

// Applies a choice now where the backend is live (Game: the game's own size; a table's Scale after a probe).
void RrApply(const RrView& v, const RR::Choice& c) {
	if (v.backend == RrBackend::Live) {
		Loader::LiveRenderScale::Request(static_cast<float>(RR::ScaleFor(c, v.game, v.max, v.output_h)));
	} else if (v.backend == RrBackend::Table) {
		NativeUpscaler::RenderResolutionSet(static_cast<int>(c.kind), c.value, v.live);
	} else if (v.backend == RrBackend::Step) {
		Loader::RenderStepTable::Request(static_cast<int>(c.kind), c.value);
	} else if (v.backend == RrBackend::Mode) {
		Loader::RenderModeTable::Request(static_cast<int>(c.kind), c.value); // (not live: the next start's)
	} else if (v.backend == RrBackend::Bounds) {
		Loader::RenderDrsBounds::Request(static_cast<int>(c.kind), c.value, c.floor);
	} else if (v.backend == RrBackend::Tier) {
		Loader::RenderFixedTier::Request(static_cast<int>(c.kind), c.value);
	}
}

// Left / Right on the two rows. The first row's new kind starts at the size rendered now (Game: the game's own), so
// switching it changes as little as possible; the second row steps the value (no wrap: each step is one change of the
// render size). Written to the menu file at once, applied now where live.
void StepRenderResolution(UpscalingItem item, int step) {
	namespace Live   = Loader::LiveRenderScale;
	const RrView  v  = RrViewNow();
	if (v.backend == RrBackend::None || v.unavailable) return;
	const RrShown s  = RrDisplayChoice(v);
	RR::Choice    to = s.c;
	if (item == UpItemRenderMode) {
		to.kind = RR::StepKind(s.c.kind, step);
		if (to.kind == RR::Kind::Scale && v.scales.empty()) to.kind = RR::StepKind(to.kind, step); // (Astro Bot: Fixed only)
		int now_h = 0, now_pct = 100;
		if (v.backend == RrBackend::Live) {
			now_h   = RR::HeightOf(Live::Scale(), v.output_h);
			now_pct = v.game > 0 ? static_cast<int>(std::lround(Live::Scale() / v.game * 100.0)) : 100;
		} else if (v.backend == RrBackend::Step || v.backend == RrBackend::Mode || v.backend == RrBackend::Bounds ||
		           v.backend == RrBackend::Tier) {
			now_h   = v.now_h > 0 ? v.now_h : (v.heights.empty() ? 0 : v.heights.front());
			now_pct = v.ps5_h > 0 && v.now_h > 0 ? static_cast<int>(std::lround(100.0 * v.now_h / v.ps5_h)) : 100;
		} else {
			const auto i = NativeUpscaler::RenderResolutionState();
			// (the height the Scale in use comes to, not the measured one: while the mode's best size is looked for, that is the best)
			const RR::Choice in_use = RrShownChoice(v).c;
			const int        held   = in_use.kind == RR::Kind::Scale ? RrHeight(v, in_use) : 0;
			now_h        = held > 0 ? held : i.now_h > 0 ? i.now_h : v.target_h;
			now_pct      = i.mode_best_h > 0 && i.now_h > 0 ? static_cast<int>(std::lround(100.0 * i.now_h / i.mode_best_h)) : 100;
		}
		to.value = to.kind == RR::Kind::Scale ? RR::Snap(v.scales, now_pct) : to.kind == RR::Kind::Fixed ? RR::Snap(v.heights, now_h) : 0;
	} else if (item == UpItemRenderFloor) { // the lower limit shown now, one step; the game's own height is no floor line
		const int f = RR::StepValue(RrFloorHeights(v, s.c), RrFloorHeight(v, s.c), step);
		to.floor    = f == RrGameFloorHeight() ? 0 : f;
	} else if (s.c.kind == RR::Kind::Scale) {
		to.value = RR::StepValue(v.scales, s.c.value, step);
	} else if (s.c.kind == RR::Kind::Fixed) {
		to.value = RR::StepValue(v.heights, s.c.value, step);
	}
	if (to == s.c) return;
	if (v.live) { // staged until Apply (a choice back at the one in use is no change)
		const RR::Choice in_use = RrShownChoice(v).c;
		std::scoped_lock lock(g_stage_mutex);
		g_staged.rr     = to != in_use;
		g_staged.render = to;
		return;
	}
	{
		NextStartChoice(); // loaded before the change
		std::scoped_lock lock(g_next_mutex);
		g_next.render = RR::Key(to);
	}
	SaveMenuChoice();
	RrApply(v, to);
}

// HLX DLSS backend (next start): KYTY_HLX_BACKEND in the menu file, read by the run script (a value the game's env file pins wins
// over it). Offered when the helper has the Vulkan route: the run script's KYTY_MENU_HLX_VULKAN is 1, or "built" when
// HelixSR's Vulkan kernels are built already. No line until the player picks a value.
bool HlxBackendOffered() {
	const char* v = std::getenv("KYTY_MENU_HLX_VULKAN");
	return NativeUpscaler::TitleSupported() && v != nullptr && v[0] != '\0';
}

std::string HlxBackendNext() { // "vulkan", or anything else (D3D12)
	const NextStart next = NextStartChoice();
	const char*     v    = std::getenv("KYTY_HLX_BACKEND");
	return !next.hlx_backend.empty() ? next.hlx_backend : v != nullptr ? v : "";
}

// ---- menu V2: the image options of this title (graphics/picture/control/imageOptions.h) ----
// The Graphics tab's rows, their greyed options with reasons, the memory and status lines come from
// Picture::Control::Resolve over what Kyty knows of the title now. The engine still applies its own rules.
namespace IP = Picture::Control;
// MAKO FG's files on this PC: a package or program named, or the model the Decky plugin or the Graphics tab's MAKO FG
// model row downloads (makoSwitches.h ModelFolder). The model is checked again after a download (MakoModel::Installed).
bool MakoPackage() {
	static const bool named = [] {
		const auto set = [](const char* n) {
			const char* v = std::getenv(n);
			return v != nullptr && v[0] != '\0';
		};
		return set("KYTY_MAKO_FG_PACKAGE") || set("KYTY_MAKO_FG_HOST");
	}();
	return named || MakoModel::Installed() || !MakoModel::HostPath().empty(); // (the downloaded program brings its model)
}
std::vector<int> EnvHeights(const char* name) {
	std::vector<int> out;
	for (const auto& h: SplitList(std::getenv(name))) {
		if (const int v = std::atoi(h.c_str()); v > 0 && out.size() < 8) out.push_back(v);
	}
	return out;
}
// A MAKO FG Advanced row's value: the menu file's next-start line, else this start's environment, else the default.
MakoVariant::Kind MakoKind(const NextStart& n) { // the variant row: the menu file's line, else this start's (makoVariant.h)
	return n.framegen_rows[0].empty() ? MakoVariant::Current() : MakoVariant::From(n.framegen_rows[0].c_str(), nullptr, nullptr, false);
}
bool FrameGenRowOn(const NextStart& n, int i) {
	if (!n.framegen_rows[i].empty()) return n.framegen_rows[i] != "0";
	const char* e = FrameGenStart(i);
	return e == nullptr || e[0] == '\0' || e[0] == '1';
}
// The Frame rate cap is said in frames a second of the rate the title has now, so this is read for every picture of the menu.
IP::DisplayState DisplayNow() {
	return {.hdr        = PresentationHdr(), // (the presenter's swapchain: HDR10 or SDR; G38)
	        .refresh_hz = static_cast<int>(VideoOut::VideoOutVblankHz()),
	        .own_cap    = VideoOut::VideoOutTitleFlipRate(),
	        .game_waits = !VideoOut::Vrr::Active() && !Picture::Control::ReadPaceSettings().On(),
	        .keeps_speed = Loader::TimeStep::Active(),
	        .takes_40 = VideoOut::Vrr::Takes40(VideoOut::Vrr::Active(), VideoOut::Vrr::DisplayHz())};
}
struct V2Image {
	IP::TitleCaps     caps;
	IP::ImageSettings now, want; // the rows without the staged choices (a next-start line as chosen), and with them
	IP::ImageSettings run;       // what runs: this start's source, output and render size, not the next one's
	IP::DisplayState  disp;
	IP::Plan          plan_now, plan, plan_run;
};
std::string V2Strip(std::string v); // (below)

// What runs other than asked (G47): the run script's (KYTY_FALLBACKS, read once), without the rows the player has
// applied since (g_fb_over), and Kyty's own since.
// Whether Kyty's upscalers take another output during play. Not where the engine takes it itself, and not in a start that told the game of a 1080p screen.
bool OutputApplies() {
	return (NativeUpscaler::TitleSupported() || (NativeUpscaler::PssrRoute() && NativeUpscaler::UpscalerCanChange())) && !ScreenOf1080() && !Loader::RenderDrsBounds::State().target;
}
const std::vector<IP::Fallback>& StartFallbacks() {
	static const std::vector<IP::Fallback> start = IP::ParseFallbacks(std::getenv("KYTY_FALLBACKS"));
	return start;
}
unsigned FallbackBit(IP::RowKey k) {
	return k < IP::RowKey::Count ? 1u << static_cast<unsigned>(k) : 0u;
}
bool StartFallbackOver(const IP::Fallback& f) {
	return (g_fb_over.load() & FallbackBit(IP::FallbackRow(f.row))) != 0;
}
std::vector<IP::Fallback> FallbacksNow() {
	std::vector<IP::Fallback> start = StartFallbacks();
	std::erase_if(start, StartFallbackOver);
	return IP::MergeFallbacks(start, IP::RunningFallbacks().All());
}

// `staged` false: without the staged choices, which may never be applied (the plan file).
V2Image V2ImageNow(bool staged = true) {
	using namespace NativeUpscaler;
	V2Image          im;
	const RrView     v    = RrViewNow();
	const Staged     st   = staged ? StagedNow() : Staged {};
	const NextStart  next = NextStartChoice();
	const auto&      t    = RunningTitle();
	auto&            c    = im.caps;
	c.title_id            = t.id;
	c.backend             = static_cast<IP::Backend>(static_cast<int>(v.backend)); // (the same order)
	c.backend_unavailable = v.unavailable;
	c.backend_live        = v.live;
	c.profile             = TitleSupported();
	c.profile_untested    = c.profile && std::getenv("KYTY_MENU_PROFILE_UNTESTED") != nullptr &&
	                        std::string(std::getenv("KYTY_MENU_PROFILE_UNTESTED")) == "1"; // (run script: game.untested_title_ids)
	c.despeckle_route     = DespeckleApplies(UpscalerKind::Hlx);
	c.outputs_kyty        = EnvHeights("KYTY_MENU_OUTPUT_HLX");
	c.outputs_game        = EnvHeights("KYTY_MENU_OUTPUT_GAME");
	const auto drs        = Loader::RenderDrsBounds::State();
	c.output_caps_render  = drs.target;
	c.output_live         = drs.target;
	c.output_apply        = OutputApplies();
	if (const int h = StartOutputHeight(); h > 0) { // the output this start runs at is one the title takes (G41)
		auto& o = ScreenOf1080() ? c.outputs_game : c.outputs_kyty;
		if (std::find(o.begin(), o.end(), h) == o.end()) o.push_back(h);
	}
	c.pssr_path           = Loader::PssrUnlock::Find(IP::Catalog::CanonicalTitle(t.id.c_str()), t.version.c_str()) != nullptr; // (pssrUnlock.h)
	c.pssr_runs           = PssrRoute() && UpscalerCanChange();
	c.pssr_live           = Loader::LiveRenderScale::Pssr() || v.backend == RrBackend::Bounds; // (the bounds hold on either path)
	c.fg_guides           = c.profile; // (the menu offers FSR 3 on every title with a profile)
	c.hudless             = FgHasHudless();
	c.files_there[static_cast<size_t>(Picture::FrameGen::Maker::Mako)] = MakoPackage();
	c.mako_program        = !MakoModel::HostPath().empty();
	c.mako_at_start       = Picture::Control::Mako::Selected();
	c.mako_live           = Picture::Control::Mako::LocalSelected() && c.profile; // (SetFrameGen's rule: G67)
#ifdef KYTY_MAKO_DYNAMIC
	c.mako_dynamic        = true; // (this build runs MAKO FG at the dynamic cadence: nativeUpscaler.h)
#endif
	c.fg_dynamic_only     = FgDynamicOnly();
	for (size_t i = 0; i < c.framegen_mib.size(); i++) c.framegen_mib[i] = FrameGenCostMiB(static_cast<FrameGenMode>(i));
	for (size_t i = 0; i < c.library_missing.size(); i++) c.library_missing[i] = UpscalerLibraryMissing(static_cast<UpscalerKind>(i));
	if (const char* m = std::getenv("KYTY_HLX_MISSING")) c.hlx_missing = m; // (run script: HLX not set up; G47)
	c.own_stretches       = GameStretches();
	c.sdr_composite_only  = CompositeSdrOnly();
	c.hlx_backend_row     = HlxBackendOffered();
	c.preset_rows         = v.backend == RrBackend::None && RenderChoices().size() > 1; // (the preset patches: G15)
	c.ps5_h               = v.ps5_h;
	c.render_heights      = v.heights;
	if (c.preset_rows) {
		for (const auto& p: RenderChoices()) {
			if (const int h = PresetHeightOf(p); h > 0) c.render_heights.push_back(h);
		}
	}
	c.output_h            = v.output_h > 0 ? v.output_h : 2160;
	c.pass_output_h       = PassLines();
	im.disp               = DisplayNow();
	auto& n               = im.now;
	n.env_set             = IP::EnvSetRows(std::getenv("KYTY_ENV_FILE_KEYS")); // (greyed: pinned in the env file, KYTYPS5_PIN; G21)
	// A row the env file sets shows the env file's value (G62); the menu file's line stays as it is.
	const auto env_row    = [&](IP::RowKey k, const char* key) { return IP::EnvRowValue(n.env_set, k, std::getenv(key)); };
	n.render              = RrShownChoice(v).c;
	if (const char* e = env_row(IP::RowKey::Render, "KYTY_RENDER_RESOLUTION")) n.render = RR::Parse(e);
	// (Game, with bounds of the engine's: the most its dynamic resolution goes to, which is what an upscaler is laid out for)
	const auto size_of    = [&v](const RR::Choice& c) { return v.backend == RrBackend::Bounds ? RrCeilingHeight(v, c) : RrHeight(v, c); };
	n.render_h            = v.backend != RrBackend::None ? size_of(n.render) : 0;
	n.render_follows      = v.backend == RrBackend::Table && RrShownChoice(v).title_default && env_row(IP::RowKey::Render, "KYTY_RENDER_RESOLUTION") == nullptr;
	if (v.backend == RrBackend::Live && v.live && v.now_h > 0) n.render_h = v.now_h; // the size the title renders at now: with a Kyty upscaler, its startup preset's (G39)
	if (c.preset_rows) { // the next start's preset as Fixed at its height (none, or dynamic: the game's own)
		const int h = PresetHeightOf(next.preset);
		n.render    = h > 0 ? RR::Choice {RR::Kind::Fixed, h} : RR::Choice {RR::Kind::Game, 0};
		n.render_h  = h;
	}
	n.upscaler            = CurrentSettings().upscaler;
	// The row shows what was asked (greyed with its reason); the status line says what runs (G47 G2)
	if (const auto asked = UpscalerStoodInFor(); asked != UpscalerKind::Game && n.upscaler == Picture::Upscale::Of(asked).stand_in) n.upscaler = asked;
	const char* src_env   = env_row(IP::RowKey::Source, "KYTY_IMAGE_SOURCE");
	// (no choice made here: what the start was given, by the game's settings file or its defaults)
	const char* src_start = std::getenv("KYTY_IMAGE_SOURCE");
	const std::string src = src_env != nullptr ? std::string(src_env) : !next.source.empty() ? next.source : std::string(src_start != nullptr ? src_start : "");
	const bool pro_pssr   = PssrRoute() && !Loader::PssrUnlock::Enabled(); // (Pro mode: the game asks for PSSR by itself, whatever the row says)
	n.source              = src == "pssr" || pro_pssr ? IP::Source::Pssr : IP::Source::Standard;
	n.sharpen             = Sharpen();
	n.despeckle           = Despeckle();
	n.framegen            = FrameGen();
	const char* out_env   = env_row(IP::RowKey::Output, "KYTY_UPSCALE_OUTPUT");
	n.output              = std::atoi(out_env != nullptr ? out_env : next.output.c_str());
	if (c.output_apply && n.upscaler != UpscalerKind::Game) n.output = CurrentSettings().output_h; // (what it makes now)
	n.fps_cap             = VideoOut::VideoOutFlipRateOverride();
	const char* hb_env    = env_row(IP::RowKey::HlxBackend, "KYTY_HLX_BACKEND");
	n.hlx_vulkan          = (hb_env != nullptr ? std::string(hb_env) : HlxBackendNext()) == "vulkan";
	if (const char* tr = std::getenv("KYTYPS5_TRINITY")) n.pro_mode = std::strcmp(tr, "1") == 0; // (this start's; G28)
	n.mako_kyty       = MakoKind(next) != MakoVariant::Kind::Program;
	n.real_draw_ahead = FrameGenRowOn(next, 1);
	n.mako_hud_mask   = FrameGenRowOn(next, 2);
	n.real_pace_lead  = FrameGenRowOn(next, 3);
	n.mako_flow       = MakoKind(next) != MakoVariant::Kind::Game;
	im.want           = n;
	if (st.rr) {
		im.want.render   = st.render;
		im.want.render_h = size_of(st.render);
		im.want.render_follows = false;
	}
	if (st.up) {
		im.want.upscaler = st.upscaler;
	} else if (!next.upscaler.empty()) {
		im.want.upscaler = IP::UpscalerOfKey(next.upscaler);
	}
	if (st.out) im.want.output = st.output;
	if (st.mv) {
		im.want.mako_kyty = st.variant != MakoVariant::Kind::Program;
		im.want.mako_flow = st.variant != MakoVariant::Kind::Game;
	}
	if (st.fg) {
		im.want.framegen = st.framegen;
	} else if (!next.framegen.empty()) {
		im.want.framegen = IP::FrameGenOfKey(next.framegen);
	}
	const auto room = staged ? MenuBudget() : IP::MemBudget {.fit = UpscalerFitsItsImages()}; // (the plan file is read when the game is gone, and its memory with it)
	im.plan_now = IP::Resolve(c, n, im.disp, room);
	im.plan     = IP::Resolve(c, im.want, im.disp, st.rr ? MenuBudget(&im.want) : room);
	// What runs: the source and the output size are this start's (an output the engine takes live: the one it writes at
	// now), and so is the render size of a backend that sets it at start.
	im.run        = n;
	im.run.source = PssrRoute() ? IP::Source::Pssr : IP::Source::Standard;
	im.run.output = drs.target ? (drs.output_h >= 2160 ? 0 : drs.output_h) : c.output_apply && im.run.upscaler != UpscalerKind::Game ? n.output : StartOutputHeight();
	if (v.backend == RrBackend::Mode || v.backend == RrBackend::Tier || (v.backend == RrBackend::Live && !v.live)) {
		im.run.render_h = v.now_h;
	} else if (v.backend == RrBackend::Bounds) {
		if (v.now_h > 0) im.run.render_h = v.now_h; // (the upper limit in place: never above the output chosen)
	} else if (v.backend == RrBackend::Table) {
		const auto       i = RenderResolutionState();
		const RR::Choice in_use {static_cast<RR::Kind>(i.kind), i.value};
		im.run.render   = in_use.kind != RR::Kind::Default ? in_use : RrDefaultChoice(v).c; // (no line at the start: the title default's)
		im.run.render_h = RrHeight(v, im.run.render);
	} else if (c.preset_rows) {
		const char* patch  = std::getenv("KYTY_RENDER_PRESET_PATCH");
		const char* preset = std::getenv("KYTY_UPSCALE_PRESET");
		const int   h      = patch != nullptr && patch[0] != '\0' && preset != nullptr ? PresetHeightOf(preset) : 0;
		im.run.render      = h > 0 ? RR::Choice {RR::Kind::Fixed, h} : RR::Choice {RR::Kind::Game, 0};
		im.run.render_h    = h;
	}
	im.plan_run           = IP::Resolve(c, im.run, im.disp, room);
	auto fallbacks        = FallbacksNow();
	if (!staged) std::erase_if(fallbacks, IP::BetweenScenes); // (the plan file: what this run was like)
	im.plan_now.fallbacks = im.plan.fallbacks = im.plan_run.fallbacks = std::move(fallbacks);
	const auto& instead   = im.plan_run.fallbacks;
	im.run.hlx_vulkan     = IP::HlxVulkanAsked() && std::none_of(instead.begin(), instead.end(), [](const auto& f) { return f.row == "hlx_backend"; });
	bool stands_in = false;
	for (const auto& f: im.plan_run.fallbacks) {
		stands_in = stands_in || (f.row == "upscaler" && (f.running == UpscalerName(UpscalerKind::Game) || f.running == "Plain scaling (softer)" || f.running == "Off"));
	}
	im.plan_run.output_h = IP::OutputNow(im.plan_run, im.run, {.screen_1080   = ScreenOf1080(),
	                                                           .stands_in     = stands_in,
	                                                           .made          = MadeLines(),
	                                                           .engine_writes = drs.target,
	                                                           .unused        = OutputUnused()});
	// The render rows' steps as this backend offers them now, for the plan file: Decky's rows use them instead of its own
	// lists (gaps.md G27). Value row: "scale:<N>" then "fixed:<H>", with the menu's text; Lowest: the floor heights.
	if (v.backend != RrBackend::None && !v.unavailable) {
		auto& rv = im.plan.rows[static_cast<size_t>(IP::RowKey::RenderValue)].values;
		for (const int pct: v.scales) {
			if (rv.size() < 32) rv.push_back({"scale:" + std::to_string(pct), V2Strip(RrValueText(v, RrShown {RR::Choice {RR::Kind::Scale, pct}}))});
		}
		for (const int h: v.heights) {
			if (rv.size() < 32) rv.push_back({"fixed:" + std::to_string(h), V2Strip(RrValueText(v, RrShown {RR::Choice {RR::Kind::Fixed, h}}))});
		}
		auto& lo = im.plan.rows[static_cast<size_t>(IP::RowKey::Lowest)].values;
		for (const int h: RrFloorHeights(v, im.want.render)) {
			if (lo.size() < 32) lo.push_back({std::to_string(h), std::to_string(h) + "p"});
		}
	}
	return im;
}
// The option `i` of row `k` as the plan has it (ok, reason, when).
const IP::OptionState& V2Opt(const IP::Plan& p, IP::RowKey k, int i) {
	static const IP::OptionState none;
	const auto& o = p.Row(k).options;
	return i >= 0 && i < static_cast<int>(o.size()) ? o[static_cast<size_t>(i)] : none;
}

// Left / Right on a pad's Player value. Where pads join, None is one of the values: the pad's player leaves.
constexpr int kNoPlayer = -1;
constexpr int kNoStep   = -2;
int  StepPlayer(int player, int step);
void PutPad(const Libs::Controller::PadEntry& pad, int step) {
	const int player = step == 0 ? 0 : StepPlayer(pad.player, step);
	if (player >= 0) {
		(void)Libs::Controller::PadAssign(pad.id, player);
	} else if (player == kNoPlayer) {
		Libs::Controller::PlayerLeave(pad.player);
	}
}

// The player after (step 1) or before (-1) `player` (-1: none), skipping the keyboard's own player.
// Where pads join: 1 to 4, then none, without going round.
int StepPlayer(int player, int step) {
    const int own = Libs::Controller::KeyboardPlayerSetting() - 1; // -1 when the keyboard is shared
    if (Libs::Controller::PadsJoin()) {
        if (player < 0 && step > 0) {
            const int next = Libs::Controller::NextPlayer(); // (Cross makes it player 1)
            return next > 0 ? next : kNoStep;
        }
        for (int p = player + step; p >= 0; p += step) {
            if (p >= Config::MAX_PLAYERS) {
                return player > 0 ? kNoPlayer : kNoStep;
            }
            if (p != own) {
                return p;
            }
        }
        return kNoStep;
    }
    int p = player < 0 ? (step > 0 ? -1 : 0) : player;
    for (int i = 0; i < Config::MAX_PLAYERS; i++) {
        p = (p + step + Config::MAX_PLAYERS) % Config::MAX_PLAYERS;
        if (p != own) {
            return p;
        }
    }
    return kNoStep;
}

// Controllers page: Left / Right on a pad's row moves it to another player; the pad keeps that player until it
// disconnects. Cross on a pad's row opens its page (Cross on its Player row makes it player 1). Cross or Left / Right
// on the keyboard row moves the keyboard.
void ActivateControllers(int selected, int step) {
    const PadRows rows = ReadPadRows();
    if (selected < rows.n) {
        PutPad(rows.pads[static_cast<size_t>(selected)], step);
    } else if (selected == rows.Keyboard()) {
        Libs::Controller::CycleKeyboardPlayer();
    }
}

// A pad's page (Cross on its row of the Controllers page): its player, its kind's strengths and button mapping. The
// strengths and the mapping belong to the kind (every Steam Controller, every DualSense, ...) and are saved at once
// (libs/padProfiles.h).
namespace Profiles   = Libs::Controller::PadProfiles;
namespace PadShaping = Libs::Controller::PadShaping;
enum class PadRow : uint8_t {
	Player, Scope, Vibration, Triggers, GripSpeaker, Speaker, Receiver, Click, Light, StickZone, TriggerStart, TriggerEnd,
	Mapping, Back
};
constexpr int kVibrationSteps[] = {-1, 0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
constexpr int kTriggerSteps[]   = {-1, 0, 25, 50, 75, 100};
constexpr int kSpeakerSteps[]   = {-1, 0, 5, 12, 25, 42, 70, 100, 150, 200};
constexpr int kClickSteps[]     = {-1, 0, 25, 50, 100, 150, 200};
constexpr int kLightSteps[]     = {-1, PadShaping::kLightBright, PadShaping::kLightMedium, PadShaping::kLightDim};
constexpr int kStickZoneSteps[] = {-1, 0, 5, 10, 15, 20, 25, 30};
constexpr int kStartSteps[]     = {-1, 0, 5, 10, 15, 20, 30, 40, 50};
constexpr int kEndSteps[]       = {-1, 100, 95, 90, 85, 80, 70, 60, 50};

const Libs::Controller::PadEntry* FindPad(const PadRows& rows, int id) {
	for (int i = 0; i < rows.n; i++) {
		if (rows.pads[static_cast<size_t>(i)].id == id) {
			return &rows.pads[static_cast<size_t>(i)];
		}
	}
	return nullptr;
}

// The settings of any kind of controller that has the part.
void PadPartRows(int id, std::vector<PadRow>* rows) {
	auto* pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(id));
	if (pad == nullptr) return;
	if (SDL_GetBooleanProperty(SDL_GetGamepadProperties(pad), SDL_PROP_GAMEPAD_CAP_RGB_LED_BOOLEAN, false)) {
		rows->push_back(PadRow::Light);
	}
	if (SDL_GamepadHasAxis(pad, SDL_GAMEPAD_AXIS_LEFTX) || SDL_GamepadHasAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX)) {
		rows->push_back(PadRow::StickZone);
	}
	switch (SDL_GetGamepadType(pad)) { // ZL and ZR are buttons that SDL gives as axes: no way to set
		case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
		case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
		case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
		case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return;
		default: break;
	}
	if (SDL_GamepadHasAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) || SDL_GamepadHasAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
		rows->push_back(PadRow::TriggerStart);
		rows->push_back(PadRow::TriggerEnd);
	}
}

std::vector<PadRow> PadPageRows(int id) {
	if (id == Libs::Controller::HEADSET_PAD_ID) { // (always player 1, no mapping: libs/headsetPad.h)
		std::vector<PadRow> rows {PadRow::StickZone, PadRow::TriggerStart, PadRow::TriggerEnd, PadRow::Back};
		if (!Profiles::Title().empty()) {
			rows.insert(rows.begin(), PadRow::Scope);
		}
		return rows;
	}
	if (FindPad(ReadPadRows(), id) == nullptr) {
		return {PadRow::Back}; // disconnected
	}
	std::vector<PadRow> rows {PadRow::Player};
	if (!Profiles::Title().empty()) {
		rows.push_back(PadRow::Scope); // this game / every game, as on the mapping page
	}
	rows.push_back(PadRow::Vibration);
	if (Profiles::PadKind(id) == "dualsense") {
		rows.push_back(PadRow::Triggers);
		rows.push_back(PadRow::Speaker);
	}
	if (Profiles::PadKind(id) == "steam") {
		// The pad speaker port on the grips (off by default), then its volume while it is on.
		if (Libs::Controller::SteamGrip::Supported(id)) {
			rows.push_back(PadRow::GripSpeaker);
		}
		if (Libs::Controller::SteamGrip::SpeakerEnabled(id)) {
			rows.push_back(PadRow::Speaker);
		}
		if (Libs::Controller::SteamGrip::OnReceiver(id)) {
			rows.push_back(PadRow::Receiver);
		}
		rows.push_back(PadRow::Click);
	}
	PadPartRows(id, &rows);
	rows.push_back(PadRow::Mapping);
	rows.push_back(PadRow::Back);
	return rows;
}

// Mapping page rows: kScopeRow (this game / every game, when the game is known), indices into Profiles::kSources for
// the buttons and triggers the pad has, kResetRow, kBackRow.
constexpr int kScopeRow = -1;
constexpr int kResetRow = -2;
constexpr int kBackRow  = -3;
std::vector<int> MappingRows(int id) {
	std::vector<int> rows;
	auto*            pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(id));
	if (pad != nullptr && !Profiles::PadKind(id).empty()) {
		if (!Profiles::Title().empty()) {
			rows.push_back(kScopeRow);
		}
		for (int i = 0; i < Profiles::kSourceCount; i++) {
			const auto& source = Profiles::kSources[i];
			if (source.button != SDL_GAMEPAD_BUTTON_INVALID ? SDL_GamepadHasButton(pad, source.button)
			                                                : SDL_GamepadHasAxis(pad, source.axis)) {
				rows.push_back(i);
			}
		}
		rows.push_back(kResetRow);
	}
	rows.push_back(kBackRow);
	return rows;
}


// The rows that are a number in the profile, with the values Left / Right goes through (-1: no line).
struct PadNumber {
	PadRow               row;
	Profiles::Strength   strength;
	std::span<const int> steps;
	const char*          label;
};
constexpr PadNumber kPadNumbers[] = {
    {PadRow::Vibration, Profiles::Strength::Vibration, kVibrationSteps, "Vibration strength"},
    {PadRow::Triggers, Profiles::Strength::TriggerEffects, kTriggerSteps, "Adaptive trigger strength"},
    {PadRow::Speaker, Profiles::Strength::SpeakerVolume, kSpeakerSteps, "Speaker volume"},
    {PadRow::Click, Profiles::Strength::TrackpadClick, kClickSteps, "Trackpad click feedback"},
    {PadRow::Light, Profiles::Strength::LightBrightness, kLightSteps, "Light brightness"},
    {PadRow::StickZone, Profiles::Strength::StickDeadZone, kStickZoneSteps, "Stick dead zone"},
    {PadRow::TriggerStart, Profiles::Strength::TriggerStart, kStartSteps, "Trigger start"},
    {PadRow::TriggerEnd, Profiles::Strength::TriggerEnd, kEndSteps, "Trigger end"},
};
const PadNumber* NumberOf(PadRow row) {
	const auto* it = std::find_if(std::begin(kPadNumbers), std::end(kPadNumbers), [row](const PadNumber& n) { return n.row == row; });
	return it != std::end(kPadNumbers) ? it : nullptr;
}

int StepIn(std::span<const int> steps, int value, int step) {
	int at = 0;
	for (size_t i = 0; i < steps.size(); i++) {
		if (steps[i] == value) {
			at = static_cast<int>(i);
		}
	}
	const int n = static_cast<int>(steps.size());
	return steps[static_cast<size_t>((at + step + n) % n)];
}

void StepPadRow(const MenuState& state, PadRow row, int step) {
	const int  id    = state.pad;
	const bool title = !state.all_games;
	if (row == PadRow::Scope) {
		MenuState next = state;
		next.all_games = !state.all_games;
		SetState(next);
		return;
	}
	if (row == PadRow::Player) {
		const auto* e = FindPad(ReadPadRows(), id);
		if (e != nullptr) {
			PutPad(*e, step);
		}
	} else if (const auto* number = NumberOf(row); number != nullptr) {
		// Steps from the value shown: in this game's scope without its own line, the line for every game.
		const auto strength = number->strength;
		const int  value    = title ? Profiles::StrengthPercent(id, strength) : Profiles::StrengthPercentIn(id, strength, false);
		Profiles::SetStrengthPercentIn(id, strength, title, StepIn(number->steps, value, step == 0 ? 1 : step));
		if (row == PadRow::Light) {
			Libs::Controller::PadLightChanged();
		}
	} else if (row == PadRow::GripSpeaker || row == PadRow::Receiver) {
		constexpr int kSwitchSteps[] = {-1, 0, 1}; // default (env), off, on
		const auto option = row == PadRow::GripSpeaker ? Profiles::Option::GripSpeaker : Profiles::Option::ReceiverMono;
		const int  value  = title ? Profiles::OptionValue(id, option) : Profiles::OptionValueIn(id, option, false);
		Profiles::SetOptionValueIn(id, option, title, StepIn(kSwitchSteps, value, step == 0 ? 1 : step));
		if (row == PadRow::Receiver) {
			Libs::Controller::SteamGrip::Restart(id); // the report format is chosen when the grip sender starts
		}
	}
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

int TargetIndex(const std::string& target) {
	for (int i = 0; i < Profiles::kTargetCount; i++) {
		if (target == Profiles::kTargets[i].target) {
			return i;
		}
	}
	return -1;
}

std::string TargetLabel(const std::string& target) {
	const int i = TargetIndex(target);
	return i >= 0 ? Profiles::kTargets[i].label : target;
}

// The mapping rows' value without a line in any layer: what the source does then on this pad.
std::string DefaultLabel(int pad, const char* source) {
	const auto control = HostInputPadDefault(pad, source);
	return control.empty() ? "Default" : "Default (" + TargetLabel(control) + ")";
}

void StepMappingRow(const MenuState& state, int row, int step) {
	if (row == kScopeRow) {
		MenuState next = state;
		next.all_games = !state.all_games;
		SetState(next);
		return;
	}
	if (row == kResetRow) {
		if (step == 0) {
			Profiles::ResetMapping(state.pad, !state.all_games);
		}
	} else if (row >= 0) {
		const char* source = Profiles::kSources[row].name;
		const auto  at     = std::max(TargetIndex(Profiles::TargetIn(state.pad, source, !state.all_games)), 0);
		const int   n      = Profiles::kTargetCount;
		Profiles::SetTarget(state.pad, source, !state.all_games,
		                    Profiles::kTargets[(at + (step == 0 ? 1 : step) + n) % n].target);
	}
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

std::string CheatMessage() {
    std::scoped_lock lock(g_mutex);
    return g_cheat_message;
}
void SetCheatMessage(std::string message) {
    {
        std::scoped_lock lock(g_mutex);
        g_cheat_message = std::move(message);
    }
    g_revision.fetch_add(1, std::memory_order_acq_rel);
}

const char* MonitoringLabel(int mode) {
	switch (mode) {
		case 1: return "FPS";
		case 2: return "Bar";
		case 3: return "Compact";
		case 4: return "Full";
		default: return "Off";
	}
}

void StepMonitoring(int step) {
	SetPerformanceOverlayMode((PerformanceOverlayMode() + step + 5) % 5);
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

// "The game's own" flip rate chosen in the menu (or KYTY_FLIP_RATE=title at start, which is how the menu file keeps
// that choice): saved as KYTY_FLIP_RATE=title, so that a title default (the open-world title's is 1) does not come
// back at the next start. Without it a rate the menu never touched is not written, as before.
bool g_flip_rate_title = [] {
	const char* v = std::getenv("KYTY_FLIP_RATE");
	return v != nullptr && std::string(v) == "title";
}();

// The Controller prompts row (Controllers tab; loader/padGlyphs.h): once it changed the choice, the menu file gets a
// KYTY_PAD_GLYPHS line (the run script passes it at the next start; a value the title's env file pins wins over it).
std::atomic<bool> g_pad_prompts_set {false};
// (The Console tab's "Pause in menu" and "Headphones" rows are for every game: menuEveryGame.h keeps them in
// env-default, not in this file. A line of theirs left here by an earlier build is dropped at the next save.)

// The run script passes KYTY_MENU_SETTINGS (~/.config/KytyPS5-Native/menu/<title id>): the upscaler, frame
// generation and flip rate cap chosen on the Upscaling page are written there, and the next start uses them.
// Every change calls SaveMenuChoice (below); with menu V2 the file is written once, when the menu closes.
void SaveMenuChoiceNow() {
	const char* path = std::getenv("KYTY_MENU_SETTINGS");
	if (path == nullptr || path[0] == '\0') {
		return;
	}
	using namespace NativeUpscaler;
	// The render (KYTY_UPSCALE_PRESET, KYTY_RENDER_RESOLUTION) and output (KYTY_UPSCALE_OUTPUT) lines come from the
	// rows' choice. Other
	// lines are kept as they are; so are the upscaler, frame generation and flip rate lines of a title without an
	// upscaler profile, whose page has no rows for them.
	// (a title with a PSSR route and no upscaler profile, PPSA07631: its Upscaler row is saved too; the route takes it)
	const auto&            running   = RunningTitle();
	const bool             supported = TitleSupported() ||
	                       Loader::PssrUnlock::Find(IP::Catalog::CanonicalTitle(running.id.c_str()), running.version.c_str()) != nullptr;
	NextStart              next      = NextStartChoice();
	// Menu V2: a next-start choice the image pipeline greys (another row blocks it, a missing package) is not written:
	// the line keeps its default (Picture::Control::Resolve, the rows' reasons).
	const V2Image im = V2ImageNow();
	std::string   said; // (G47 G4: a notice when what is left out changes, not a silent default next start)
	const auto    blocked = [&im, &said](IP::RowKey k, const std::string& value) {
            const int i = IP::OptionIndex(k, value);
            if (i < 0 || V2Opt(im.plan, k, i).ok) return false;
            said += std::string(said.empty() ? "" : "\n") + IP::RowLabel(k) + " " + IP::OptionLabel(k, i) + ": " +
                    IP::ReasonText(V2Opt(im.plan, k, i).reason);
            return true;
	};
	if (blocked(IP::RowKey::Output, next.output)) {
		next.output.clear();
		next.output_line = false;
		// (live: the size in use goes on, so it is the one kept)
		if (const auto drs = Loader::RenderDrsBounds::State(); drs.target) {
			const std::string now = std::to_string(drs.output_h);
			if (const int i = IP::OptionIndex(IP::RowKey::Output, now); i >= 0 && V2Opt(im.plan, IP::RowKey::Output, i).ok) next.output = now;
		}
	}
	if (blocked(IP::RowKey::Upscaler, next.upscaler)) next.upscaler.clear();
	if (blocked(IP::RowKey::Source, next.source)) next.source.clear();
	if (blocked(IP::RowKey::FrameGen, next.framegen)) next.framegen.clear();
	if (blocked(IP::RowKey::MakoVariant, next.framegen_rows[0])) next.framegen_rows[0].clear();
	if (blocked(IP::RowKey::MakoHudMask, next.framegen_rows[2])) next.framegen_rows[2].clear();
	static std::mutex  said_mutex;
	static std::string last_said;
	bool               news = false;
	{
		std::scoped_lock lock(said_mutex);
		news      = said != last_said;
		last_said = said;
	}
	if (news) {
		if (!said.empty()) {
			std::fprintf(stderr, "game menu: not saved for the next start: %s\n", said.c_str());
			NotifySystemMessage("Not saved for the next start", said);
		}
	}
	std::vector<std::string> kept;
	bool had_upscaler = false, had_framegen = false; // (menu V2: such a line is kept up to date, not dropped)
	std::array<bool, static_cast<size_t>(PostFx::Value::Count)> had_neutral {}; // a post-processing line with the neutral value
	if (FILE* old = std::fopen(path, "r")) {
		char line[256];
		while (std::fgets(line, sizeof(line), old) != nullptr) {
			std::string l(line);
			if (l.empty() || l == "\n") continue;
			if (l.back() != '\n') l += '\n';
			const std::string key = l.substr(0, l.find('='));
			had_upscaler = had_upscaler || key == "KYTY_UPSCALER";
			had_framegen = had_framegen || key == "KYTY_FRAMEGEN";
			if (key == "KYTY_UPSCALE_PRESET" || key == "KYTY_UPSCALE_OUTPUT" || key == "KYTY_HLX_BACKEND" || key == "KYTY_RENDER_RESOLUTION") continue;
			if (supported && (key == "KYTY_UPSCALER" || key == "KYTY_FRAMEGEN" || key == "KYTY_FLIP_RATE" || key == "KYTY_HLX_DESPECKLE")) continue;
			if (!supported && key == "KYTY_FRAMEGEN" && !next.framegen.empty()) continue; // (written below)
			if (key == "KYTY_SHARPEN" || key == "KYTY_UPSCALER_SHARPNESS") continue; // (the Sharpening row's line, below)
			if (key == "KYTY_UPSCALER_FIT") continue; // (from when it was a row; nobody reads it here)
			if ((key == "KYTY_IMAGE_SOURCE" || key == kFrameGenKeys[0] || key == kFrameGenKeys[1] ||
			                 key == kFrameGenKeys[2] || key == kFrameGenKeys[3] || key == kFrameGenFormerKeys[1] || key == kFrameGenFormerKeys[3] ||
			                 key == "KYTY_MAKO_FG_RUNTIME" || key == "KYTY_MAKO_FG_MOTION")) {
				continue; // (the next-start rows' lines, below, from NextStartChoice)
			}
			if (key.rfind("KYTY_POSTFX_", 0) == 0 && key != "KYTY_POSTFX_LUT") { // (PostFx::SaveLines writes them)
				for (int i = PicDeband; i <= PicBrightness; i++) {
					const auto v = static_cast<PostFx::Value>(i);
					if (key == PostFx::EnvName(v) && std::atoi(l.c_str() + key.size() + 1) == PostFx::RangeOf(v).neutral) had_neutral[static_cast<size_t>(i)] = true;
				}
				continue;
			}
			// (the former "Audio reflections" row's lines: AudioPropagation is always on now)
			if (key == "KYTY_AUDIO_PROPAGATION" || key == "KYTY_AUDIO_PROPAGATION_GAIN") continue;
			if (key == "KYTY_PAD_GLYPHS" && g_pad_prompts_set.load()) continue;
			if (key == "KYTY_MENU_PAUSE" || key == "KYTY_AUDIO_HEADPHONES") continue; // (every game: env-default)
			kept.push_back(l);
		}
		std::fclose(old);
	}
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
	const std::string tmp = std::string(path) + ".new";
	if (FILE* f = std::fopen(tmp.c_str(), "w")) {
		if (supported) {
			const unsigned user = g_user_set.load();
			if (!next.upscaler.empty()) { // (the next start's: a title whose Upscaler row does not change during play)
				std::fprintf(f, "KYTY_UPSCALER=%s\n", next.upscaler.c_str());
			} else if (had_upscaler || (user & kUserUpscaler) != 0) {
				std::fprintf(f, "KYTY_UPSCALER=%s\n", IP::UpscalerKey(CurrentSettings().upscaler));
			}
			if (!next.framegen.empty()) { // (the next start's: MAKO FG or FSR 3 across the start-only switch)
				std::fprintf(f, "KYTY_FRAMEGEN=%s\n", next.framegen.c_str());
			} else if (had_framegen || (user & kUserFrameGen) != 0) {
				std::fprintf(f, "KYTY_FRAMEGEN=%s\n", IP::FrameGenKey(FrameGen()));
			}
			if (const int d = NativeUpscaler::Despeckle(); d != 1) { // (the composite route's clean-up; without the line: 1)
				std::fprintf(f, "KYTY_HLX_DESPECKLE=%d\n", d);
			}
			if (const int flip = VideoOut::VideoOutFlipRateOverride(); flip >= 0) {
				std::fprintf(f, "KYTY_FLIP_RATE=%s\n", IP::OptionValue(IP::RowKey::FpsCap, IP::CapOption(flip)));
			} else if (g_flip_rate_title) {
				std::fprintf(f, "KYTY_FLIP_RATE=title\n");
			}
		}
		if (!supported && !next.framegen.empty()) std::fprintf(f, "KYTY_FRAMEGEN=%s\n", next.framegen.c_str());
		for (const auto& l: kept) {
			std::fputs(l.c_str(), f);
		}
		if (!next.preset.empty()) {
			std::fprintf(f, "KYTY_UPSCALE_PRESET=%s\n", next.preset.c_str());
		}
		if (next.output_line || next.output != next.output_start) { // (4K over the start's own: a 2160 line, which the run script keeps)
			std::fprintf(f, "KYTY_UPSCALE_OUTPUT=%s\n", next.output.empty() ? "2160" : next.output.c_str());
		}
		if (!next.hlx_backend.empty()) {
			std::fprintf(f, "KYTY_HLX_BACKEND=%s\n", next.hlx_backend.c_str());
		}
		if (!next.render.empty()) {
			std::fprintf(f, "KYTY_RENDER_RESOLUTION=%s\n", next.render.c_str());
		}
		if (!next.source.empty()) std::fprintf(f, "KYTY_IMAGE_SOURCE=%s\n", next.source.c_str());
		for (const auto& [key, value]: Picture::Control::FrameGenLines(next.framegen_rows)) std::fprintf(f, "%s=%s\n", key.c_str(), value.c_str());
		// The Sharpening row (every title; the upscaler's own or CAS). Without the line: Game.
		if (const int sh = NativeUpscaler::Sharpen(); sh >= 0) std::fprintf(f, "KYTY_SHARPEN=%s\n", Picture::Control::SharpenValue(sh).c_str());
		std::fputs(PostFx::SaveLines().c_str(), f);
		// A neutral value over another one of the start's (the game's settings file) needs a line, or that one comes back.
		for (int i = PicDeband; i <= PicBrightness; i++) {
			const auto  v = static_cast<PostFx::Value>(i);
			const int   g = PostFx::RangeOf(v).neutral;
			const char* e = std::getenv(PostFx::EnvName(v));
			if (PostFx::Get(v) == g && (had_neutral[static_cast<size_t>(i)] || (e != nullptr && e[0] != '\0' && std::atoi(e) != g))) {
				std::fprintf(f, "%s=%d\n", PostFx::EnvName(v), g);
			}
		}
		if (g_pad_prompts_set.load()) {
			std::fprintf(f, "KYTY_PAD_GLYPHS=%s\n", Loader::PadGlyphs::ChoiceValue(Loader::PadGlyphs::CurrentChoice()));
		}
		if (std::fclose(f) == 0) {
			std::rename(tmp.c_str(), path);
		}
	}
	// The launcher's record of the two rows it shares (launcherMenu.h): the player's choices only.
	const unsigned    user    = g_user_set.load();
	const std::string up      = !next.upscaler.empty() ? next.upscaler : (user & kUserUpscaler) != 0 ? IP::UpscalerKey(CurrentSettings().upscaler) : "";
	const std::string fg      = !next.framegen.empty() ? next.framegen : (user & kUserFrameGen) != 0 ? IP::FrameGenKey(FrameGen()) : "";
	const char*       variant = std::getenv("KYTY_MAKO_FG_VARIANT");
	LauncherMenu::Save(std::getenv("KYTY_LAUNCHER_MENU"), up,
	                   LauncherMenu::FrameGenName(fg, !next.framegen_rows[0].empty() ? next.framegen_rows[0] : variant != nullptr ? variant : ""));
}

// Menu V2, a title whose engine takes the upscale target itself (loader/renderDrsBounds): the target follows the Upscale to
// row as the running upscaler's plan has it. A greyed size is only shown, with its reason, and the size in use goes on; it
// is sent once another row's change makes it valid (each change ends in SaveMenuChoice).
void V2SendOutput() {
	if (!Loader::RenderDrsBounds::State().target) return;
	const V2Image im = V2ImageNow();
	const int     i  = im.plan_now.Row(IP::RowKey::Output).selected;
	if (V2Opt(im.plan_now, IP::RowKey::Output, i).ok) Loader::RenderDrsBounds::RequestOutput(std::atoi(IP::OptionValue(IP::RowKey::Output, i)));
}

void SaveMenuChoice() {
	V2SendOutput();
	if (GameMenuOpen()) {
		g_save_pending.store(true);
		return;
	}
	SaveMenuChoiceNow();
}

// Upscaling page: the upscaler switches live (next frame). Resolution and preset come from the game's settings in
// the launcher, because the title sizes its frame for them.
// Menu V2, the Graphics tab: Left / Right on an image pipeline row. Options step in the catalog's order and may land
// on a greyed one (shown with its reason); Apply leaves a greyed staged choice out (ApplyStaged), and a greyed
// next-start choice is not written (SaveMenuChoiceNow).
// What the user chose when a download was offered: made the choice once the files are there (menu thread only).
std::string g_after_model;   // the Frame generation value (mako, mako_dynamic); "" none
bool        g_after_program = false; // the variant row's Original MAKO FG program
// A dialog the user closed without accepting: the option is then stepped onto as any other greyed one (no dialog on
// every step past it); Cross on the row opens the dialog again (V2Download).
bool g_declined_model   = false;
bool g_declined_program = false;
void V2MakoAsk();
void V2MakoProgramAsk();

// The Frame generation row's choice: staged (Square applies) where it can change now, else the next start's.
void V2SetFrameGen(const V2Image& im, int to) {
	using namespace NativeUpscaler;
	const IP::RowKey k    = IP::RowKey::FrameGen;
	const bool       next = V2Opt(im.plan, k, to).when == IP::When::NextStart;
	{
		std::scoped_lock lock(g_next_mutex);
		g_next.framegen = next ? IP::OptionValue(k, to) : "";
	}
	std::scoped_lock lock(g_stage_mutex);
	g_staged.fg       = !next && static_cast<IP::FrameGenMode>(to) != FrameGen();
	g_staged.framegen = static_cast<IP::FrameGenMode>(to);
}

// The MAKO FG variant row's choice: staged (Square applies; the presenter then makes a new generator) where it can
// change during play, else the next start's. Until a staged choice is applied the menu file keeps what runs.
void V2SetVariant(const V2Image& im, int to) {
	const IP::RowKey k    = IP::RowKey::MakoVariant;
	const auto       kind = MakoVariant::From(IP::OptionValue(k, to), nullptr, nullptr, false);
	const bool       next = V2Opt(im.plan, k, to).when == IP::When::NextStart;
	{
		std::scoped_lock lock(g_next_mutex);
		g_next.framegen_rows[0] = MakoVariant::Value(next ? kind : MakoVariant::Current());
	}
	std::scoped_lock lock(g_stage_mutex);
	g_staged.mv      = !next && kind != MakoVariant::Current();
	g_staged.variant = kind;
}

void V2StepImage(IP::RowKey k, int step) {
	using namespace NativeUpscaler;
	const auto cyc = [step](int at, int n) { return n <= 0 ? 0 : ((at < 0 ? 0 : at) + (step < 0 ? n - 1 : 1)) % n; };
	const auto toggle = [](std::string& v, const char* a, const char* b, bool now_a) { v = now_a ? b : a; }; // (a -> b -> a)
	const V2Image im = V2ImageNow();
	NextStartChoice(); // (loaded before a change)
	// A choice whose files are not on this PC: its licence dialog first; the choice is made once the download is done
	// (V2AfterDownloads). Without the helper the option is chosen greyed, as any other blocked one.
	if (MakoModel::Available() && MakoModel::Get(MakoModel::What::Model).job != MakoModel::Job::Running &&
	    MakoModel::Get(MakoModel::What::Program).job != MakoModel::Job::Running) {
		if (k == IP::RowKey::FrameGen && !g_declined_model) {
			const int to = cyc(static_cast<int>(im.want.framegen), IP::OptionCount(k));
			if (V2Opt(im.plan, k, to).reason == "missing:mako_package") {
				g_after_model = IP::OptionValue(k, to);
				V2MakoAsk();
				return;
			}
		}
		if (k == IP::RowKey::MakoVariant && !g_declined_program) {
			const int to = cyc(!im.want.mako_kyty ? 2 : im.want.mako_flow ? 0 : 1, 3);
			if (V2Opt(im.plan, k, to).reason == "missing:mako_program") {
				g_after_program = true;
				V2MakoProgramAsk();
				return;
			}
		}
	}
	switch (k) {
		case IP::RowKey::Upscaler: {
			const int  to   = cyc(static_cast<int>(im.want.upscaler), IP::OptionCount(k));
			const auto kind = static_cast<IP::UpscalerKind>(to);
			const bool next = V2Opt(im.plan, k, to).when == IP::When::NextStart; // (a PSSR route alone: chosen for the next start)
			{
				std::scoped_lock lock(g_next_mutex);
				g_next.upscaler = next && to != static_cast<int>(im.now.upscaler) ? IP::OptionValue(k, to) : "";
			}
			std::scoped_lock lock(g_stage_mutex);
			g_staged.up       = !next && kind != CurrentSettings().upscaler;
			g_staged.upscaler = kind;
			break;
		}
		case IP::RowKey::FrameGen: V2SetFrameGen(im, cyc(static_cast<int>(im.want.framegen), IP::OptionCount(k))); break;
		case IP::RowKey::MakoVariant: V2SetVariant(im, cyc(!im.want.mako_kyty ? 2 : im.want.mako_flow ? 0 : 1, 3)); break;
		case IP::RowKey::Sharpen: SetSharpen(std::clamp(Sharpen() + (step < 0 ? -1 : 1), -1, 10)); break;
		case IP::RowKey::Despeckle: SetDespeckle(cyc(Despeckle(), 3)); break;
		case IP::RowKey::FpsCap: {
			const int to      = IP::StepCap(im.now.fps_cap, step, im.disp);
			g_flip_rate_title = to < 0;
			VideoOut::VideoOutSetFlipRateOverride(to);
			break;
		}
		default: {
			// Upscale to, where Kyty's upscaler that is chosen takes another one during play: with Apply, as the upscaler itself.
			const int  shown         = im.plan.Row(IP::RowKey::Output).selected; // (an unknown value runs as 4K)
			const int  output_to     = cyc(shown >= 0 ? shown : IP::OptionIndex(IP::RowKey::Output, ""), IP::OptionCount(IP::RowKey::Output));
			const bool output_staged = im.plan.Row(IP::RowKey::Output).when == IP::When::Apply;
			if (k == IP::RowKey::Output) {
				std::scoped_lock lock(g_stage_mutex);
				g_staged.output = std::atoi(IP::OptionValue(k, output_to));
				g_staged.out    = output_staged && g_staged.output != RR::ReducedOutput(im.now.output);
			}
			std::scoped_lock lock(g_next_mutex);
			switch (k) {
				case IP::RowKey::Source: // (the plan's: PSSR also where a Kyty upscaler implies it, Picture::Control::Resolve)
					toggle(g_next.source, "pssr", "standard", im.plan.Row(IP::RowKey::Source).selected == 1);
					break;
				case IP::RowKey::Output: {
					if (output_staged) break;
					g_next.output      = IP::OptionValue(k, output_to);
					g_next.output_line = true;
					// (a title whose engine takes the target itself: SaveMenuChoice below sends it, V2SendOutput)
					break;
				}
				case IP::RowKey::RealDrawAhead: toggle(g_next.framegen_rows[1], "1", "0", im.want.real_draw_ahead); break;
				case IP::RowKey::MakoHudMask: toggle(g_next.framegen_rows[2], "1", "0", im.want.mako_hud_mask); break;
				case IP::RowKey::RealPaceLead: toggle(g_next.framegen_rows[3], "1", "0", im.want.real_pace_lead); break;
				default: break;
			}
			break;
		}
	}
	SaveMenuChoice();
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

void StepUpscaling(UpscalingItem item, int step) {
	if (item == UpItemRenderMode || item == UpItemRenderValue || item == UpItemRenderFloor) { // written to the menu file, applied now where live
		StepRenderResolution(item, step);
		g_revision.fetch_add(1, std::memory_order_acq_rel);
		return;
	}
	if (item == UpItemHlxBackend) { // D3D12 <-> Vulkan for the next start, written to the menu file now
		const std::string next = HlxBackendNext() == "vulkan" ? "d3d12" : "vulkan";
		{
			std::scoped_lock lock(g_next_mutex); // (HlxBackendNext loaded the menu file)
			g_next.hlx_backend = next;
		}
		SaveMenuChoice();
		g_revision.fetch_add(1, std::memory_order_acq_rel);
		return;
	}
}

// Picture page: a value steps by its menu step within its range, live (the next frame), and is kept in the menu file.
void StepPicture(int item, int step) {
	if (item < PicSharpen || item > PicLut) {
		return;
	}
	const auto v = static_cast<PostFx::Value>(item);
	if (v == PostFx::Value::LutMix && PostFx::LutPath().empty()) {
		return;
	}
	PostFx::Set(v, PostFx::Get(v) + step * PostFx::RangeOf(v).step);
	SaveMenuChoice();
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}


std::string PictureLabel(PostFx::Value v) {
	using PostFx::Value;
	const int x = PostFx::Get(v);
	char      buf[48];
	switch (v) {
		case Value::Sharpen:
			if (x == 0) return "< Off >";
			std::snprintf(buf, sizeof(buf), "< %d%% >", x);
			break;
		case Value::Deband: {
			static const char* const kLevels[] = {"Off", "Low", "Medium", "High"};
			std::snprintf(buf, sizeof(buf), "< %s >", kLevels[std::clamp(x, 0, 3)]);
			break;
		}
		case Value::Vibrance: std::snprintf(buf, sizeof(buf), x > 0 ? "< +%d >" : "< %d >", x); break;
		case Value::Gamma: std::snprintf(buf, sizeof(buf), "< %.2f >", static_cast<double>(x) / 100.0); break;
		case Value::LutMix:
			if (PostFx::LutPath().empty()) return "no LUT file";
			if (x == 0) return "< Off >";
			std::snprintf(buf, sizeof(buf), "< %d%% >", x);
			break;
		default: std::snprintf(buf, sizeof(buf), "< %d%% >", x); break;
	}
	return buf;
}

void LeaveGame() {
	SDL_Event quit {};
	quit.type = SDL_EVENT_QUIT;
	SDL_PushEvent(&quit);
}

void ApplyStaged(MenuState after);
void KeepResolve(bool keep);
bool LeavePrompt(const MenuState& from, MenuState to);
bool V2AskRestart(MenuState then);
void V2MenuOpened();

// Graphics settings row `row` (GraphicsRowAt): Cross or Left / Right on a setting stages the next value; Cross on an
// action runs it.
void ActivateGraphics(int row, int step) {
	namespace Gfx   = Loader::GraphicsSettings;
	const auto snap = Gfx::Snapshot();
	const int  n    = static_cast<int>(snap.settings.size());
	if (!snap.active || row < 0 || row >= n + static_cast<int>(GfxActionCount)) {
		return;
	}
	if (row < n) {
		if (step == 0) {
			return; // (Cross never steps a value)
		}
		(void)Gfx::StageStep(snap.settings[static_cast<size_t>(row)].id, step);
		return;
	}
	if (step != 0) {
		return;
	}
	switch (row - n) {
		case GfxApply: (void)Gfx::ApplyStaged(nullptr); break;
		case GfxSave: (void)Gfx::SaveConfig(nullptr); break;
		case GfxRestore: (void)Gfx::RestoreGameValues(nullptr); break;
		default: break;
	}
}

// The leave prompt's answer (LeaveItem).
void AnswerLeave(int answer) {
	if (answer == LeaveApply) {
		ApplyStaged(g_leave_to);
	} else if (answer == LeaveDiscard) {
		{
			std::scoped_lock lock(g_stage_mutex);
			g_staged = {};
		}
		SetState(g_leave_to);
	} else {
		SetState(g_leave_back);
	}
}

// menu V2: a held D-pad direction repeats after 400 ms, 8 steps a second, 16 after 1.5 s. An SDL timer posts a
// user event back to the window thread (ProcessGameMenuInput), which steps as for a press. Up / Down everywhere (a
// held one stops at the first and last row); Left / Right only where a value clamps (Post-processing), never on a row
// whose step restarts or resizes something.
std::atomic<int>      g_held {0}; // the SDL_GamepadButton held + 1, 0 none
std::atomic<uint64_t> g_held_since_ns {0};
Uint32                g_repeat_event = 0; // window thread
SDL_TimerID           g_repeat_timer = 0; // window thread

Uint32 RepeatTick(void* /*userdata*/, SDL_TimerID /*timer*/, Uint32 /*interval*/) {
	const int held = g_held.load();
	if (held == 0) {
		return 0;
	}
	SDL_Event e {};
	e.type      = g_repeat_event;
	e.user.code = held;
	SDL_PushEvent(&e);
	return (SDL_GetTicksNS() - g_held_since_ns.load()) >= 1500000000ull ? 62 : 125;
}

void HoldStart(SDL_GamepadButton button) {
	if (g_repeat_event == 0) {
		g_repeat_event = SDL_RegisterEvents(1);
		if (g_repeat_event == 0) {
			return;
		}
	}
	HoldStop();
	g_held_since_ns.store(SDL_GetTicksNS());
	g_held.store(static_cast<int>(button) + 1);
	g_repeat_timer = SDL_AddTimer(400, RepeatTick, nullptr);
}

void HoldStop() {
	g_held.store(0);
	if (g_repeat_timer != 0) {
		SDL_RemoveTimer(g_repeat_timer);
		g_repeat_timer = 0;
	}
}

// ---- menu V2: Apply, keep / revert, the leave prompt ----
constexpr int         kKeepTick         = -1; // user.code of the keep dialog's 1 s tick (a held button's is button + 1)
constexpr uint64_t    kKeepSeconds      = 15;
SDL_TimerID           g_keep_timer      = 0; // window thread

Uint32 KeepTick(void* /*userdata*/, SDL_TimerID /*timer*/, Uint32 /*interval*/) {
	SDL_Event e {};
	e.type      = g_repeat_event;
	e.user.code = kKeepTick;
	SDL_PushEvent(&e);
	return 1000;
}

void KeepTimerStop() {
	if (g_keep_timer != 0) {
		SDL_RemoveTimer(g_keep_timer);
		g_keep_timer = 0;
	}
}

// Applies the staged rows together and opens the keep / revert dialog; `after`: where Keep or Revert goes.
void OutputLineBack(const KeepState& k) { // the menu file's line as it was: a choice that is not kept leaves none
	std::scoped_lock lock(g_next_mutex);
	g_next.output      = k.output;
	g_next.output_line = k.output_line;
}

void ApplyStaged(MenuState after) {
	using namespace NativeUpscaler;
	const V2Image im = V2ImageNow(); // (while they are staged: they are judged together, as the rows show them)
	Staged        st;
	{
		std::scoped_lock lock(g_stage_mutex);
		st       = g_staged;
		g_staged = {};
	}
	// The row can show an output that is not in use while the game's own upscaler runs: one of Kyty's starts with the one that is shown.
	if (const int shown = RR::ReducedOutput(im.want.output); st.up && st.upscaler != UpscalerKind::Game && im.caps.output_apply && !st.out &&
	    shown != CurrentSettings().output_h && V2Opt(im.plan, IP::RowKey::Output, im.plan.Row(IP::RowKey::Output).selected).ok) {
		st.out    = true;
		st.output = shown;
	}
	for (const auto& o: IP::LeaveOut(im.plan, &st)) { // (greyed; said on screen, not only in the log: G47 G3)
		std::fprintf(stderr, "game menu: %s %s left out: %s\n", IP::RowName(o.row), IP::OptionValue(o.row, o.option), o.reason.c_str());
		NotifySystemMessage("Not applied", std::string(IP::RowLabel(o.row)) + " " + IP::OptionLabel(o.row, o.option) + ": " + IP::ReasonText(o.reason));
	}
	if (st.Count() == 0) {
		SetState(after);
		return;
	}
	KeepState k;
	k.active   = true;
	k.after    = after;
	k.user_set = g_user_set.load();
	k.fb_over  = g_fb_over.load();
	k.before   = st;
	NextStartChoice(); // (loaded before a change)
	std::vector<std::string> again; // (FallbackNoticeTick's keys: row|asked|running)
	IP::Apply(st, {
	    .render = [&k](const RR::Choice& to) {
		    const RrView v  = RrViewNow();
		    k.before.render = RrShownChoice(v).c;
		    {
			    std::scoped_lock lock(g_next_mutex);
			    k.render_line = g_next.render;
			    g_next.render = RR::Key(to);
		    }
		    g_fb_over.fetch_or(FallbackBit(IP::RowKey::Render));
		    IP::ClearFallback("render");
		    RrApply(v, to);
	    },
	    .upscaler = [&k, &again](UpscalerKind to) {
		    k.before.upscaler = CurrentSettings().upscaler;
		    ApplySettings({.upscaler = to});
		    // Refused (its library is missing: ApplySettings reported it, G47): nothing to keep or revert for the upscaler
		    k.before.up = CurrentSettings().upscaler == to;
		    if (k.before.up) {
			    g_user_set.fetch_or(kUserUpscaler);
			    g_fb_over.fetch_or(FallbackBit(IP::RowKey::Upscaler));
		    }
		    again.push_back(std::string("upscaler|") + UpscalerName(to) + "|");
	    },
	    .framegen = [&k, &again](FrameGenMode to) {
		    k.before.framegen = FrameGen();
		    SetFrameGen(to);
		    g_user_set.fetch_or(kUserFrameGen);
		    g_fb_over.fetch_or(FallbackBit(IP::RowKey::FrameGen));
		    again.push_back(std::string("framegen|") + FrameGenName(to) + "|");
	    },
	    .variant = [&k](MakoVariant::Kind to) { // the presenter frees the running generator and makes the new one at its next frame (makoVariant.h)
		    k.before.variant = MakoVariant::Current();
		    {
			    std::scoped_lock lock(g_next_mutex);
			    k.variant_line          = g_next.framegen_rows[0];
			    g_next.framegen_rows[0] = MakoVariant::Value(to);
		    }
		    MakoVariant::SetCurrent(to);
		    std::fprintf(stderr, "game menu: MAKO FG variant %s applied\n", MakoVariant::Value(to));
	    },
	    .output = [&k](int to) { // (the upscaler starts again for it: Picture::Run::Changes::ApplyNow)
		    k.before.output = CurrentSettings().output_h;
		    {
			    std::scoped_lock lock(g_next_mutex);
			    k.output           = g_next.output;
			    k.output_line      = g_next.output_line;
			    g_next.output      = to == 0 ? "" : std::to_string(to);
			    g_next.output_line = true;
		    }
		    g_fb_over.fetch_or(FallbackBit(IP::RowKey::Output));
		    IP::ClearFallback("output");
		    ApplySettings({.output_h = to});
		    k.before.out = CurrentSettings().output_h == to;
		    if (!k.before.out) OutputLineBack(k);
	    },
	});
	if (!again.empty()) {
		std::scoped_lock lock(g_stage_mutex);
		g_fallback_again = std::move(again);
	}
	SaveMenuChoice(); // (written when the menu closes, the revert's values if it reverts)
	if (k.before.Count() == 0) { // (a refused upscaler alone: FallbackNoticeTick's dialog says why)
		g_plan_dirty.store(true);
		std::fprintf(stderr, "game menu: nothing applied, nothing to keep\n");
		SetState(after);
		return;
	}
	k.deadline_ns = SDL_GetTicksNS() + kKeepSeconds * 1000000000ull;
	{
		std::scoped_lock lock(g_stage_mutex);
		g_keep = k;
	}
	if (g_repeat_event == 0) {
		g_repeat_event = SDL_RegisterEvents(1);
	}
	KeepTimerStop();
	if (g_repeat_event != 0) {
		g_keep_timer = SDL_AddTimer(1000, KeepTick, nullptr);
	}
	g_plan_dirty.store(true); // (the plan file: at the next overlay frame)
	std::fprintf(stderr, "game menu: applied%s%s%s%s%s; keep or revert within %llu s\n", k.before.up ? " upscaler" : "", st.fg ? " frame-generation" : "",
	             st.rr ? " render-resolution" : "", st.mv ? " mako-variant" : "", k.before.out ? " output" : "",
	             static_cast<unsigned long long>(kKeepSeconds));
	SetState({Page::ConfirmKeep, 0});
}

// The keep dialog's answer (Keep, Revert, Circle / PS, or the timer: Revert).
void KeepResolve(bool keep) {
	using namespace NativeUpscaler;
	KeepState k;
	{
		std::scoped_lock lock(g_stage_mutex);
		k      = g_keep;
		g_keep = {};
	}
	KeepTimerStop();
	if (!k.active) {
		return;
	}
	if (!keep) {
		IP::Revert(k.before, {
		    .render = [&k](const RR::Choice& to) {
			    {
				    std::scoped_lock lock(g_next_mutex);
				    g_next.render = k.render_line;
			    }
			    RrApply(RrViewNow(), to);
		    },
		    .upscaler = [](UpscalerKind to) { ApplySettings({.upscaler = to}); },
		    .framegen = [](FrameGenMode to) { SetFrameGen(to); },
		    .variant = [&k](MakoVariant::Kind to) {
			    {
				    std::scoped_lock lock(g_next_mutex);
				    g_next.framegen_rows[0] = k.variant_line;
			    }
			    MakoVariant::SetCurrent(to);
		    },
		    .output = [&k](int to) {
			    OutputLineBack(k);
			    ApplySettings({.output_h = to});
		    },
		});
		g_user_set.store(k.user_set);
		g_fb_over.store(k.fb_over);
		SaveMenuChoice();
	}
	std::fprintf(stderr, "game menu: %s\n", keep ? "kept" : "reverted");
	SetState(k.after);
}

// Leaving a page with staged rows asks first: Apply / Discard / Cancel, on Cancel. True when the prompt took over.
bool LeavePrompt(const MenuState& from, MenuState to) {
	if (StagedNow().Count() == 0) {
		return false;
	}
	g_leave_back = from;
	g_leave_to   = to;
	SetState({Page::ConfirmLeave, LeaveCancel});
	return true;
}

// PS / Share + Options / F10 while the menu is open. menu V2: on the keep dialog it reverts, then closes; with
// staged rows the leave prompt comes first; on the leave prompt it discards (nothing staged ran in the game) and closes.
MenuState g_join_back; // where the question of a pad that joins goes back to (Closed, or the menu's page). Window thread.

void CloseMenu() {
	const MenuState state = GetState();
	if (state.page == Page::PadJoin) {
		SetState(g_join_back);
		return;
	}
	if (state.page == Page::ConfirmKeep) {
		{
			std::scoped_lock lock(g_stage_mutex);
			g_keep.after = {};
		}
		KeepResolve(false);
		return;
	}
	if (state.page == Page::ConfirmLeave) {
		{
			std::scoped_lock lock(g_stage_mutex);
			g_staged = {};
		}
		SetState({});
		return;
	}
	if (state.page == Page::AskRestart) {
		SetState({}); // (PS on the question: Later, and close)
		return;
	}
	if (LeavePrompt(state, {})) {
		return;
	}
	if (V2AskRestart({})) {
		return;
	}
	SetState({});
}

MenuVr::Start VrStart() {
	return MenuVr::Started(Config::VrEnabled(), std::getenv("KYTY_VR_SETTING"), std::getenv("KYTY_VR_LINK"), std::getenv("KYTY_VR_LAUNCHER"));
}

MenuVr::State VrState(const std::filesystem::path& file) {
	return MenuVr::Look(MenuVr::Read(file), VrStart(), Loader::TitleSupportsVr(), Vr::OpenXrSwitchedOn());
}

// Restart game's count (menu V2): choices made for the next start that differ from what this start began with. An empty
// value is a row the player has not chosen (preset and output: the game's own size, 4K).
int NextStartChanges() {
	using namespace NativeUpscaler;
	const NextStart n = NextStartChoice();
	NextStart       z;
	{
		std::scoped_lock lock(g_next_mutex);
		z = g_next0;
	}
	if (z.source.empty()) z.source = Loader::PssrUnlock::Enabled() ? "pssr" : "standard";
	const auto changed = [](const std::string& next, const std::string& start) { return static_cast<int>(!next.empty() && next != start); };
	int c = static_cast<int>(n.preset != z.preset);
	// (a row the game's settings file pins keeps that value at the next start too, whatever the menu file holds)
	const unsigned pinned = IP::EnvSetRows(std::getenv("KYTY_ENV_FILE_KEYS"));
	const auto     count  = [&c, pinned](IP::RowKey k, int n_changed) { c += (pinned & FallbackBit(k)) != 0 ? 0 : n_changed; };
	// (the Upscale to row is live where the engine takes the target itself, and applied where Kyty's upscaler runs)
	const bool output_waits = OutputApplies() && CurrentSettings().upscaler != UpscalerKind::Game ? RR::ReducedOutput(std::atoi(n.output.c_str())) != CurrentSettings().output_h
	                                                                                              : n.output != z.output && !Loader::RenderDrsBounds::State().target;
	count(IP::RowKey::Output, static_cast<int>(output_waits));
	count(IP::RowKey::HlxBackend, changed(n.hlx_backend, z.hlx_backend));
	count(IP::RowKey::Source, changed(n.source, z.source));
	count(IP::RowKey::RealDrawAhead, changed(n.framegen_rows[1], z.framegen_rows[1]));
	count(IP::RowKey::MakoHudMask, changed(n.framegen_rows[2], z.framegen_rows[2]));
	count(IP::RowKey::RealPaceLead, changed(n.framegen_rows[3], z.framegen_rows[3]));
	// (rows that can also change during play: against what runs)
	count(IP::RowKey::MakoVariant, changed(n.framegen_rows[0], MakoVariant::Value(MakoVariant::Current())));
	count(IP::RowKey::FrameGen, changed(n.framegen, IP::FrameGenKey(FrameGen())));
	count(IP::RowKey::Upscaler, changed(n.upscaler, IP::UpscalerKey(CurrentSettings().upscaler)));
	// ("game" is what a start without a line renders, unless the title has a default preset)
	const bool game_already = n.render == "game" && z.render.empty() && RenderDefault().empty();
	if (const RrBackend b = RrWhich(); b != RrBackend::None && !RrLive(b) && !game_already) count(IP::RowKey::Render, changed(n.render, z.render));
	if (const auto gfx = Loader::GraphicsSettings::Snapshot(); gfx.active) {
		for (const auto& s: gfx.settings) {
			c += s.pending_restart ? 1 : 0;
		}
	}
	if (const auto file = MenuVr::FileFor(std::getenv("KYTY_MENU_SETTINGS")); !file.empty()) {
		c += VrState(file).waits ? 1 : 0;
	}
	c += Loader::PadGlyphs::NeedsRestart() ? 1 : 0; // (Controller prompts chosen in a run that started without them)
	return c;
}

// ==== menu V2 step 3: one row table for every page, tabs, side panel (menu-design.md, sections 2, 4, 5) ====
// Each page is built as a list of rows (V2Build); navigation, the value arrows, staging marks, the description area
// and drawing all come from that list. What a row does is the existing code above (StepUpscaling, StepPicture,
// StepPadRow, ...): only how the menu is laid out and walked through is new. Values do not wrap: a side whose step
// would wrap has no arrow and Left / Right there do nothing. Main: Resume, Settings, Restart game, Exit game; Settings:
// the tabs (L1 / R1), each a list; a pad's page and its mapping page stay under the Controllers tab.
enum class V2Tab : int { Graphics, Picture, Game, Controllers, Console, Patches, System, Count }; // (the overlay mode: a Main page row)
constexpr const char* kV2TabNames[] = {"Graphics", "Picture", "Game", "Controllers", "Console", "Patches", "System"};
static_assert(std::size(kV2TabNames) == static_cast<size_t>(V2Tab::Count));

struct V2Row {
	std::string label, value, detail; // detail: a smaller second line under the label
	bool        can_left = false, can_right = false; // Left / Right step (the arrows shown)
	bool        submenu  = false;                    // Cross opens a page
	bool        staged   = false;                    // a staged value (Apply)
	bool        next     = false;                    // takes effect at the next start
	bool        enabled  = true;                     // greyed with the reason as its description otherwise
	bool        greyed   = false;                    // the value shown is a greyed option (its reason in the description); still steps
	bool        heading  = false;                    // a group heading (Display, Advanced): not focusable
	bool        repeat   = false;                    // a held Left / Right repeats (numbers that clamp)
	int         grade    = 0;                        // a trophy row (1 platinum .. 4 bronze): drawn with its icon
	int         image    = -1;                       // the trophy whose icon the row shows (-1: none, e.g. hidden)
	bool        dim      = false;                    // a trophy not earned yet: icon drawn faded
	float       bar      = -1.0f;                    // 0..1: a progress bar under the row (progressive trophies)
	std::string desc;
	std::function<void(int)> step;    // Left / Right, called only on a side that can step
	std::function<void()>    activate; // Cross
	std::function<void()>    reset;    // Triangle held 0.5 s: back to the default
};
// The PlayStation button icons as the PS5 shows them: the bare symbol, outlined, in the text colour; L1 / R1 in a
// rounded outline. For a headset's controllers the letter in a circle (V2IconLetter). Drawn (V2DrawIcon), no icon font. Inside running text the matching DejaVu Sans shape is used.
enum class V2Icon : uint8_t { Cross, Circle, Square, Triangle, L1, R1 };
constexpr const char* kIconSquare = "\xe2\x96\xa1"; // U+25A1 (running text)

struct V2Prompt {
	V2Icon      icon;
	std::string label;
};
// The letter in a symbol's place while the headset's controllers are used, which have A, B, X and Y; null: the symbol.
const char* V2IconLetter(V2Icon icon) {
	if (!Libs::Controller::HeadsetPadsUsedLast()) return nullptr;
	switch (icon) {
		case V2Icon::Cross: return "A";
		case V2Icon::Circle: return "B";
		case V2Icon::Square: return "X";
		case V2Icon::Triangle: return "Y";
		default: return nullptr;
	}
}
struct V2Page {
	std::string              title;   // "" none (a Settings tab: the tab bar names it)
	std::string              clock;   // "" none; the time, right of the title (the main page)
	std::vector<std::string> header;  // grey lines under the title
	std::vector<V2Row>       rows;
	std::vector<std::string> status;  // grey lines under the list (what runs now)
	std::vector<std::string> warn;    // amber lines under the list
	bool                     tabs = false;
	// A dialog answered with buttons (no rows): its prompts, shown large in the body and in the button bar, and what
	// Cross does (Circle: V2Back).
	std::vector<V2Prompt>    prompts;
	std::function<void()>    on_accept;
	// A dialog whose rows are buttons side by side in the card (the leave prompt): Left / Right move the focus
	// (MenuState::selected), Cross presses the focused one, Circle is V2Back.
	bool                     card = false;
	// A grid of choices in a card (the button picker): rows are the cells, `grid` columns, row by row. The arrows move
	// the focus (wrapping within the row / column), Cross takes the focused cell, Circle is V2Back.
	int                      grid = 0;
};

// The one dialog that comes by itself (Page::FallbackAsk) takes no OK for its first 0.4 s, for a press then is still meant for the game. A dialog
// that the player opens takes it at once. When it came, window thread.
constexpr uint64_t kUnaskedGuardNs = 400000000ull;
uint64_t           g_unasked_since = 0;

// "Restart now to apply?": asked once when the menu closes or Settings is left with next-start changes made since the
// menu opened (NextStartChanges above the count at opening, or at the last time it was asked). Window thread.
int       g_restart_seen = 0;
MenuState g_ask_then;      // where Later goes (Closed: close the menu)

void V2MenuOpened() {
	g_restart_seen = NextStartChanges();
}

bool V2AskRestart(MenuState then) {
	if (RestartExitCode() == 0) {
		return false;
	}
	const int n = NextStartChanges();
	if (n <= g_restart_seen) {
		return false;
	}
	g_restart_seen = n;
	g_ask_then     = then;
	SetState({Page::AskRestart, 0});
	return true;
}

ImFont* g_menu_font = nullptr; // DejaVu Sans, loaded by the overlay (SetGameMenuFont); null: ImGui's own font
int     g_v2_tab    = 0;       // the last tab and its row (the menu remembers them while the game runs)
int     g_v2_row[static_cast<int>(V2Tab::Count)] {};

std::vector<V2Tab> V2Tabs() {
	std::vector<V2Tab> t;
	t.push_back(V2Tab::Graphics); // (every title: Sharpening, Frame rate cap; image-pipeline-design.md)
	t.push_back(V2Tab::Picture);
	if (Loader::GraphicsSettings::Snapshot().active) t.push_back(V2Tab::Game);
	t.push_back(V2Tab::Controllers);
	t.push_back(V2Tab::Console); // (what the game is told about the console: pause with this menu, headphones)
	t.push_back(V2Tab::Patches);
	if (DeckyBundle::Available()) t.push_back(V2Tab::System); // (Kyty's own upkeep: the Decky plugin it ships)
	return t;
}

V2Tab V2TabOf(const MenuState& s) {
	const auto tabs = V2Tabs();
	const auto want = static_cast<V2Tab>(s.tab);
	return std::find(tabs.begin(), tabs.end(), want) != tabs.end() ? want : tabs.front();
}

std::string V2Strip(std::string v) { // "< x >" -> "x" (the row draws its own arrows)
	if (v.size() >= 4 && v.rfind("< ", 0) == 0 && v.compare(v.size() - 2, 2, " >") == 0) return v.substr(2, v.size() - 4);
	return v;
}

// A choice among `n` (index `at`, -1 unknown: both sides open).
void V2Sides(V2Row& r, int at, int n) {
	r.can_left  = at < 0 || at > 0;
	r.can_right = at < 0 || at < n - 1;
}

int V2IndexIn(std::span<const int> steps, int value) {
	for (size_t i = 0; i < steps.size(); i++) {
		if (steps[i] == value) return static_cast<int>(i);
	}
	return -1;
}

// Main page rows: Resume, Settings, Restart game (with the launch wrapper's restart), Exit game.
// The running game's trophies (libTrophy's copy), refreshed at most once a second while the menu builds its pages:
// one snapshot, shared by the window and render threads. Null until the game has registered its trophies.
std::shared_ptr<const LibNpTrophy2::TrophyList> V2TrophiesNow() {
	static std::mutex                                      m;
	static std::shared_ptr<const LibNpTrophy2::TrophyList> cached;
	static uint64_t                                        at = 0;
	const uint64_t                                         now = SDL_GetTicksNS();
	std::scoped_lock                                       lock(m);
	if (at == 0 || now - at > 1000000000ull) {
		auto list = LibNpTrophy2::GetTrophyList();
		cached    = list ? std::make_shared<const LibNpTrophy2::TrophyList>(std::move(*list)) : nullptr;
		at        = now;
	}
	return cached;
}

enum class V2Main : uint8_t { Resume, Overlay, Settings, Trophies, Restart, Exit };
std::vector<V2Main> V2MainRows() {
	std::vector<V2Main> m {V2Main::Resume, V2Main::Overlay, V2Main::Settings};
	if (V2TrophiesNow()) m.push_back(V2Main::Trophies);
	if (RestartExitCode() != 0) m.push_back(V2Main::Restart);
	m.push_back(V2Main::Exit);
	return m;
}
int V2MainIndex(V2Main which) {
	const auto m = V2MainRows();
	return static_cast<int>(std::find(m.begin(), m.end(), which) - m.begin());
}
MenuState V2SettingsState(int tab) {
	MenuState s;
	s.page     = Page::Settings;
	s.tab      = tab;
	s.tab      = static_cast<int>(V2TabOf(s)); // (a tab the title does not have: the first it has)
	s.selected = g_v2_row[s.tab];
	return s;
}
MenuState V2MainState(V2Main which) {
	MenuState s;
	s.page     = Page::Main;
	s.selected = V2MainIndex(which);
	return s;
}

// ---- the Graphics tab: the Upscaling page's rows ----
// The Graphics tab (image-pipeline-design.md sections 3-7; it replaced the former rows on 2026-12-18): a memory line (a
// title with a known budget), what runs and what does not run as asked at the top, then the Graphics group in frame order (Render resolution, its value, Lowest, Upscaler,
// Image source, Sharpening, Despeckle, Frame generation), Display (Output, Frame rate cap) and Advanced. Which rows
// show, when each change takes effect and which options are greyed with what reason come from Picture::Control::Resolve;
// labels and descriptions from the catalog (beta/image-options.json). Staged rows (Apply), next-start rows (↻) and the
// keep / revert prompt as before.
// The lasting-fallback dialog's fallback and text (FallbackNoticeTick, gaps.md G66), and where OK goes. Window thread.
struct FallbackShown {
	IP::Fallback             f;
	std::vector<std::string> lines;
};
FallbackShown g_fb_shown;
MenuState     g_fb_back;

// MAKO FG's model: its licence dialog (Cross: accept and download, Circle: cancel). Nothing is downloaded before that.
void V2MakoAsk() {
	MenuState s;
	s.page = Page::MakoAsk;
	s.tab  = static_cast<int>(V2Tab::Graphics);
	SetState(s);
}

// MAKO FG's own program: its terms dialog (Cross: accept and download, Circle: cancel). Nothing is downloaded before that.
void V2MakoProgramAsk() {
	MenuState s;
	s.page = Page::MakoProgramAsk;
	s.tab  = static_cast<int>(V2Tab::Graphics);
	SetState(s);
}

// A MAKO FG download on the row its choice is made on (Frame generation: the model; MAKO FG variant: the program).
// While it runs the row is its progress bar and Cross cancels it (nothing changes then); a failure is an amber line, a
// download finished in this session a status line. The dialogs: V2MakoAsk, V2MakoProgramAsk (from V2StepImage).
// `missing`: the row's chosen option is the one whose files are not here (`value`: the Frame generation value).
void V2Download(V2Page& p, V2Row& r, MakoModel::What what, bool missing, const std::string& value) {
	namespace MM = MakoModel;
	if (!MM::Available()) return;
	const bool        program = what == MM::What::Program;
	const std::string name    = program ? "MAKO FG program" : "MAKO FG model";
	const MM::Status  s       = MM::Get(what);
	if (s.job == MM::Job::Running) {
		const float f = MM::Fraction(s);
		r.value       = "Downloading " + std::to_string(static_cast<int>(f * 100.0f)) + " %";
		r.detail      = s.file.empty() || s.file == "-" ? std::string("connecting") : s.file;
		r.bar         = f;
		r.desc        = std::string("MAKO FG ") + (program ? MM::kProgramVersion : MM::kVersion) + " by Eugenio Segala, from " + MM::kSource +
		                ". Cross: cancel (nothing changes).";
		r.step        = nullptr;
		r.reset       = nullptr;
		r.activate    = [] { MakoModel::Cancel(); };
		return;
	}
	if (s.job == MM::Job::Done && s.here) p.status.push_back(name + ", " + s.time + ": " + s.text + ".");
	if (s.job == MM::Job::Failed) p.warn.push_back(name + ", " + s.time + ": " + s.text);
	if (s.job == MM::Job::Stopped) p.warn.push_back("The " + name + " download stopped before it finished. Choose it again to retry.");
	if (missing && MM::Get(program ? MM::What::Model : MM::What::Program).job != MM::Job::Running) {
		r.desc = std::string("Cross: see the ") + (program ? "terms" : "licence") + " and download. " + r.desc;
		if (program) {
			r.activate = [] {
				g_after_program = true;
				V2MakoProgramAsk();
			};
		} else {
			r.activate = [value] {
				g_after_model = value;
				V2MakoAsk();
			};
		}
	}
}

// A download the user accepted has ended: with its files there, the choice it was offered for is made (as a step onto
// it); otherwise it is dropped (the row's amber line says what happened).
void V2AfterDownloads() {
	namespace MM = MakoModel;
	if (g_after_program && MM::Get(MM::What::Program).job != MM::Job::Running) {
		g_after_program = false;
		if (!MM::HostPath().empty()) {
			NextStartChoice();
			V2SetVariant(V2ImageNow(), 2); // (staged where it can start during play)
			SaveMenuChoice();
			g_revision.fetch_add(1, std::memory_order_acq_rel);
		}
	}
	if (!g_after_model.empty() && MM::Get(MM::What::Model).job != MM::Job::Running) {
		const std::string value = std::move(g_after_model);
		g_after_model.clear();
		const int to = IP::OptionIndex(IP::RowKey::FrameGen, value);
		if (MakoPackage() && to >= 0) {
			NextStartChoice();
			V2SetFrameGen(V2ImageNow(), to);
			SaveMenuChoice();
			g_revision.fetch_add(1, std::memory_order_acq_rel);
		}
	}
}

void V2GraphicsRows(V2Page& p, const MenuState& /*state*/) {
	using namespace NativeUpscaler;
	using IP::RowKey;
	V2AfterDownloads();
	const Staged    st    = StagedNow();
	const V2Image   im    = V2ImageNow();
	const auto      shown = [&im](RowKey k) { return im.plan.Row(k).visible; };
	if (const std::string mem = IP::MemoryLine(im.plan_now, &im.plan); !mem.empty()) p.header.push_back(mem);
	p.header.push_back(IP::HeaderLine(im.plan_run, im.caps, im.run));
	for (auto& l: IP::FallbackLines(im.plan_run.fallbacks)) p.header.push_back(std::move(l));
	// Kyty's memory for an option; -1: none, or not measured.
	const auto cost_mib = [&im](RowKey k, int sel) {
		if (k == RowKey::Upscaler) return IP::UpscalerMiB(static_cast<IP::UpscalerKind>(sel), im.want.render_h, im.plan.output_h, UpscalerFitsItsImages());
		return k == RowKey::FrameGen ? im.caps.framegen_mib[static_cast<size_t>(sel)] : -1;
	};
	// A catalog row showing option `sel`: its label, greyed with its reason, the description pane (the reason, the
	// option's text, what it costs: only three lines fit).
	const auto cat_row = [&](RowKey k, int sel) {
		V2Row r;
		r.label         = IP::RowLabel(k);
		r.value         = k == RowKey::FpsCap ? IP::CapLabel(im.now.fps_cap, im.disp) : IP::OptionLabel(k, sel);
		r.step          = [k](int d) { V2StepImage(k, d); };
		const auto& row = im.plan.Row(k);
		V2Sides(r, sel, IP::OptionCount(k));
		if (!row.reason.empty()) {
			r.enabled = false;
			r.desc    = IP::ReasonText(row.reason) + ". " + IP::RowDescription(k);
			return r;
		}
		const auto& o = V2Opt(im.plan, k, sel);
		r.next        = o.when == IP::When::NextStart;
		if (!o.ok) {
			r.greyed = true;
			r.desc   = IP::ReasonText(o.reason) + ". ";
		} else {
			for (const auto& code: o.memory) r.desc += IP::ReasonText(code) + ". "; // (what will happen: before all the rest)
			if (!o.note.empty()) r.desc += IP::ReasonText(o.note) + ". "; // (usable, marked: untested)
		}
		std::string       text = k == RowKey::FpsCap ? IP::CapDescription(im.now, im.disp) : IP::OptionDescription(k, sel);
		const std::string cost = IP::CostText(k, IP::OptionValue(k, sel), im.caps.title_id, im.plan.output_h, cost_mib(k, sel), im.run.hlx_vulkan);
		if (text.empty()) text = IP::RowDescription(k); // (Sharpening's steps have none of their own)
		// (frame generation's texts end with a licence line, the only part that may be cut off)
		if (!cost.empty()) text = k == RowKey::FrameGen ? cost + " " + text : text + " " + cost;
		r.desc += text;
		return r;
	};
	const auto push = [&p](V2Row r) { p.rows.push_back(std::move(r)); };
	// "Now: ..." names what runs, not only what is chosen; nothing while that waits or is not known ("").
	const auto now_text = [](const std::string& now) { return now.empty() ? std::string() : "Now: " + now + ". "; };
	const auto running  = [&im](RowKey k, int chosen) { return IP::RunningName(im.plan_run.fallbacks, k, IP::OptionLabel(k, chosen)); };
	// A staged option: what runs now, and that Square applies it (a greyed one is not applied: its reason follows).
	const auto staged_text = [&im, now_text](RowKey k, const std::string& now, int sel) {
		return now_text(now) + (V2Opt(im.plan, k, sel).ok ? std::string(kIconSquare) + " applies. " : std::string());
	};
	const auto heading = [&p](const char* group) {
		for (const auto& g: IP::Catalog::kGroups) {
			if (std::strcmp(g.key, group) != 0) continue;
			V2Row h;
			h.label   = g.label;
			h.heading = true;
			p.rows.push_back(std::move(h));
		}
	};

	// -- Graphics --
	if (shown(RowKey::Render) && im.caps.preset_rows) { // no backend: the preset patches as Game / Fixed <height> (G15)
		const std::string cur     = NextStartChoice().preset;
		const int         h       = PresetHeightOf(cur);
		std::vector<std::string> presets; // the fixed ones offered, smallest first (RenderChoices has the largest first)
		for (const auto& c: RenderChoices()) {
			if (PresetHeightOf(c) > 0) presets.push_back(c);
		}
		std::reverse(presets.begin(), presets.end());
		const auto set = [](const std::string& preset) {
			{
				NextStartChoice();
				std::scoped_lock lock(g_next_mutex);
				g_next.preset = preset;
			}
			SaveMenuChoice();
		};
		V2Row m       = cat_row(RowKey::Render, h > 0 ? 2 : 0);
		m.can_left    = h > 0;
		m.can_right   = h == 0 && !presets.empty();
		m.step        = [set, presets, h](int d) {
            if (d < 0 && h > 0) set("");
            if (d > 0 && h == 0 && !presets.empty()) {
                const bool q = std::find(presets.begin(), presets.end(), "quality") != presets.end();
                set(q ? "quality" : presets.back());
            }
		};
		m.reset = [set] { set(""); };
		push(std::move(m));
		if (h > 0) {
			const auto it = std::find(presets.begin(), presets.end(), cur);
			const int  i  = it != presets.end() ? static_cast<int>(it - presets.begin()) : -1;
			V2Row      r;
			r.label = "Height";
			r.value = std::to_string(h) + "p (" + RenderChoiceName(cur) + ")";
			r.desc  = IP::RowDescription(RowKey::RenderValue);
			r.next  = true;
			V2Sides(r, i, static_cast<int>(presets.size()));
			r.step = [set, presets, i](int d) {
				const int to = i + (d > 0 ? 1 : -1); // (right is larger)
				if (to >= 0 && to < static_cast<int>(presets.size())) set(presets[static_cast<size_t>(to)]);
			};
			push(std::move(r));
		}
	} else if (shown(RowKey::Render)) { // the render-size backend's rows (RrView), as before
		const RrView  v    = RrViewNow();
		const RrShown s    = RrDisplayChoice(v);
		const bool    next = im.plan.Row(RowKey::Render).when == IP::When::NextStart;
		for (const UpscalingItem item: {UpItemRenderMode, UpItemRenderValue, UpItemRenderFloor}) {
			if (item == UpItemRenderValue && !shown(RowKey::RenderValue)) continue;
			if (item == UpItemRenderFloor && !shown(RowKey::Lowest)) continue;
			V2Row r;
			r.step   = [item](int d) { StepUpscaling(item, d); };
			r.next   = next;
			r.staged = st.rr;
			if (item == UpItemRenderMode) {
				r.label = IP::RowLabel(RowKey::Render);
				r.desc  = IP::RowDescription(RowKey::Render);
				if (v.unavailable) {
					r.value   = "Not available";
					r.enabled = false;
					r.desc    = IP::ReasonText("other_version") + ".";
				} else {
					const int sel = s.c.kind == RR::Kind::Scale ? 1 : s.c.kind == RR::Kind::Fixed ? 2 : 0;
					r.value       = IP::OptionLabel(RowKey::Render, sel);
					r.can_left    = sel > 0;
					r.can_right   = sel < 2;
					if (const auto& o = V2Opt(im.plan, RowKey::Render, sel); !o.ok) {
						r.greyed = true;
						r.desc   = IP::ReasonText(o.reason) + ". " + r.desc;
					}
				}
			} else if (item == UpItemRenderFloor) {
				const auto list = RrFloorHeights(v, s.c);
				const int  f    = RrFloorHeight(v, s.c);
				r.label         = IP::RowLabel(RowKey::Lowest);
				r.desc          = IP::RowDescription(RowKey::Lowest);
				r.value         = V2Strip(RrFloorText(v, s));
				r.can_left      = RR::StepValue(list, f, -1) != f;
				r.can_right     = RR::StepValue(list, f, 1) != f;
			} else {
				const auto& list = s.c.kind == RR::Kind::Scale ? v.scales : v.heights;
				r.label          = s.c.kind == RR::Kind::Scale ? "Scale" : "Height";
				r.desc           = IP::RowDescription(RowKey::RenderValue);
				r.value          = V2Strip(RrValueText(v, s));
				r.can_left       = RR::StepValue(list, s.c.value, -1) != s.c.value;
				r.can_right      = RR::StepValue(list, s.c.value, 1) != s.c.value;
			}
			if (st.rr) {
				RrShown in_use = RrShownChoice(v);
				if (!(in_use.c == im.run.render)) in_use = RrShown {im.run.render}; // (a line kept for the next start)
				std::string now;
				if (item == UpItemRenderFloor) {
					now = V2Strip(RrFloorText(v, in_use));
				} else {
					if (RrHeight(v, in_use.c) > 0) {
						now = V2Strip(RrValueText(v, in_use));
					} else if (in_use.c.kind == RR::Kind::Game) { // (its size changes with the scene; a Scale without one still waits)
						now = IP::OptionLabel(RowKey::Render, 0);
					}
					now = IP::RunningName(im.plan_run.fallbacks, RowKey::Render, now);
				}
				r.desc = now_text(now) + kIconSquare + " applies. " + r.desc;
			}
			push(std::move(r));
		}
	}
	if (shown(RowKey::Upscaler)) {
		V2Row r  = cat_row(RowKey::Upscaler, static_cast<int>(im.want.upscaler));
		r.staged = st.up;
		if (st.up) r.desc = staged_text(RowKey::Upscaler, running(RowKey::Upscaler, static_cast<int>(im.now.upscaler)), static_cast<int>(im.want.upscaler)) + r.desc;
		push(std::move(r));
	}
	// A next-start row whose choice is not the one that runs says what runs.
	const auto push_next = [&](RowKey k, int sel, int runs) {
		V2Row r = cat_row(k, sel);
		if (sel != runs && runs >= 0) r.desc = now_text(IP::OptionLabel(k, runs)) + r.desc;
		push(std::move(r));
	};
	if (shown(RowKey::Source)) { // (the plan's: implied PSSR too)
		push_next(RowKey::Source, im.plan.Row(RowKey::Source).selected, im.run.source == IP::Source::Pssr ? 1 : 0);
	}
	{
		V2Row r  = cat_row(RowKey::Sharpen, im.now.sharpen < 0 ? 0 : 1 + std::min(im.now.sharpen, 10));
		r.repeat = true;
		r.reset  = [] {
            SetSharpen(-1);
            SaveMenuChoice();
		};
		push(std::move(r));
	}
	if (shown(RowKey::Despeckle)) {
		V2Row r = cat_row(RowKey::Despeckle, std::clamp(im.now.despeckle, 0, 2));
		r.reset = [] {
			SetDespeckle(1);
			SaveMenuChoice();
		};
		push(std::move(r));
	}
	if (shown(RowKey::FrameGen)) {
		V2Row r  = cat_row(RowKey::FrameGen, static_cast<int>(im.want.framegen));
		r.staged = st.fg;
		if (st.fg) r.desc = staged_text(RowKey::FrameGen, running(RowKey::FrameGen, static_cast<int>(im.now.framegen)), static_cast<int>(im.want.framegen)) + r.desc;
		V2Download(p, r, MakoModel::What::Model, V2Opt(im.plan, RowKey::FrameGen, static_cast<int>(im.want.framegen)).reason == "missing:mako_package",
		           IP::OptionValue(RowKey::FrameGen, static_cast<int>(im.want.framegen)));
		push(std::move(r));
	}

	// (Upscale to: the size the upscaler produces, beside the upscaler's rows)
	if (shown(RowKey::Output)) {
		const int sel = std::max(im.plan.Row(RowKey::Output).selected, 0);
		// (the height that is written, as the header has it, not the start's setting; not known while the upscaler waits)
		const int  h     = im.plan_run.output_h;
		const bool known = !im.caps.output_live && !running(RowKey::Upscaler, static_cast<int>(im.now.upscaler)).empty();
		const int  runs  = known ? IP::OptionIndex(RowKey::Output, h >= 2160 ? "" : std::to_string(h)) : -1;
		if (st.out) {
			V2Row r  = cat_row(RowKey::Output, sel);
			r.staged = true;
			r.desc   = staged_text(RowKey::Output, runs >= 0 ? IP::OptionLabel(RowKey::Output, runs) : "", sel) + r.desc;
			push(std::move(r));
		} else {
			push_next(RowKey::Output, sel, runs);
		}
	}

	// -- Display --
	heading("display");
	{
		V2Row r = cat_row(RowKey::FpsCap, IP::CapOption(im.now.fps_cap));
		r.reset = [] {
			g_flip_rate_title = true;
			VideoOut::VideoOutSetFlipRateOverride(-1);
			SaveMenuChoice();
		};
		push(std::move(r));
	}

	// -- Advanced --
	bool advanced = false;
	for (const RowKey k: {RowKey::HlxBackend, RowKey::MakoVariant, RowKey::RealDrawAhead, RowKey::MakoHudMask, RowKey::RealPaceLead,
	                      RowKey::ProMode}) {
		if (!shown(k)) continue;
		if (!advanced) heading("advanced");
		advanced = true;
		if (k == RowKey::HlxBackend) {
			V2Row r = cat_row(k, im.want.hlx_vulkan ? 1 : 0);
			r.step  = [](int d) { StepUpscaling(UpItemHlxBackend, d); };
			push(std::move(r));
			continue;
		}
		const int sel = k == RowKey::MakoVariant     ? (!im.want.mako_kyty ? 2 : im.want.mako_flow ? 0 : 1)
		                : k == RowKey::RealDrawAhead ? (im.want.real_draw_ahead ? 0 : 1)
		                : k == RowKey::MakoHudMask   ? (im.want.mako_hud_mask ? 0 : 1)
		                : k == RowKey::ProMode       ? (im.want.pro_mode ? 1 : 0)
		                                             : (im.want.real_pace_lead ? 0 : 1);
		V2Row r = cat_row(k, sel);
		if (k == RowKey::MakoVariant && st.mv) {
			const auto now = MakoVariant::Current();
			const int  fg  = static_cast<int>(im.now.framegen);
			// (a variant runs only while MAKO FG does)
			const bool runs = IP::IsMako(im.now.framegen) &&
			                  running(RowKey::FrameGen, fg) == IP::OptionLabel(RowKey::FrameGen, fg);
			r.staged        = true;
			r.desc          = staged_text(k, runs ? IP::OptionLabel(k, now == MakoVariant::Kind::Program ? 2 : now == MakoVariant::Kind::Game ? 1 : 0) : "", sel) + r.desc;
		}
		if (k == RowKey::MakoVariant) V2Download(p, r, MakoModel::What::Program, V2Opt(im.plan, k, sel).reason == "missing:mako_program", "");
		push(std::move(r));
	}

	// What the upscaler does now (the engine's own line; frame generation's state is in the header), the render size's.
	// Without a profile for the title: that, since the rows are not there then.
	if (const std::string up = Status(); !up.empty()) p.status.push_back(up);
	if (const RrView v = RrViewNow(); v.backend != RrBackend::None) {
		if (const std::string rs = RrStatus(v); !rs.empty()) p.status.push_back(rs);
	}
}

void V2PictureRows(V2Page& p) {
	using PostFx::Value;
	static constexpr const char* kLabels[] = {"Sharpening (CAS)", "Debanding", "Saturation", "Vibrance", "Contrast", "Gamma", "Brightness", "Colour LUT"};
	static constexpr const char* kDescs[]  = {"", "Smooths colour bands in gradients.", "100% leaves colours as they are.",
	                                          "Saturates the dull colours more than the strong ones; 0 leaves them.", "100% leaves the picture as it is.",
	                                          "1.00 leaves the picture as it is.", "100% leaves the picture as it is.",
	                                          "How strongly this game's colour file is applied."};
	static_assert(std::size(kLabels) == std::size(kDescs));
	p.header.emplace_back("Changes show at once and are kept for this game.");
	for (int i = PicDeband; i <= PicLut; i++) { // (CAS: the Graphics tab's one Sharpening row)
		const auto v = static_cast<Value>(i);
		const auto g = PostFx::RangeOf(v);
		const int  x = PostFx::Get(v);
		V2Row      r;
		r.label     = kLabels[i];
		r.value     = V2Strip(PictureLabel(v));
		r.can_left  = x > g.min;
		r.can_right = x < g.max;
		r.repeat    = true;
		r.desc      = kDescs[i];
		r.step      = [i](int d) { StepPicture(i, d); };
		r.reset     = [v, g] {
            PostFx::Set(v, g.neutral);
            SaveMenuChoice();
            g_revision.fetch_add(1, std::memory_order_acq_rel);
		};
		if (v == Value::LutMix && PostFx::LutPath().empty()) {
			r.enabled = false;
			r.desc    = "No colour file for this game. Put one at ~/.config/KytyPS5-Native/lut/" + RunningTitle().id + ".cube, then restart the game.";
		}
		p.rows.push_back(std::move(r));
	}
}

void V2GameRows(V2Page& p) {
	namespace Gfx   = Loader::GraphicsSettings;
	const auto snap = Gfx::Snapshot();
	if (!snap.active) return;
	p.header.push_back(snap.game_name);
	const int n = static_cast<int>(snap.settings.size());
	for (int i = 0; i < n; i++) {
		const auto& v = snap.settings[static_cast<size_t>(i)];
		V2Row       r;
		r.label     = v.label;
		r.value     = v.formatted_staged;
		r.staged    = v.staged_differs;
		r.next      = v.apply_mode != Gfx::ApplyMode::Live;
		r.can_left  = true;
		r.can_right = true;
		r.detail    = (v.original_known ? "game's own: " + v.formatted_original + " \xc2\xb7 " : std::string()) + "now: " + v.formatted_effective +
		              (v.pending_restart ? " \xc2\xb7 after a restart" : "") + (v.overwritten_by_game ? " \xc2\xb7 the game set it back" : "") +
		              (v.conflict ? " \xc2\xb7 " + v.conflict_reason : std::string());
		r.desc      = v.description + (v.apply_mode == Gfx::ApplyMode::Live ? " Choose Apply below to use it." : " Choose Save below to keep it.");
		r.step   = [i](int d) { ActivateGraphics(i, d); };
		p.rows.push_back(std::move(r));
	}
	static constexpr const char* kActions[GfxActionCount] = {"Apply", "Save", "Back to the game's own settings"};
	static constexpr const char* kDescs[GfxActionCount]   = {"Applies the changes that work during play.", "Keeps your choices for this game.",
	                                                         "Every setting as the game has it. Save keeps that."};
	for (int a = 0; a < static_cast<int>(GfxActionCount); a++) {
		V2Row r;
		r.label    = kActions[a];
		r.desc     = kDescs[a];
		r.activate = [n, a] { ActivateGraphics(n + a, 0); };
		p.rows.push_back(std::move(r));
	}
	if (!snap.last_action_message.empty()) p.status.push_back(snap.last_action_message);
}

// Controller prompts (KYTY_PAD_GLYPHS, loader/padGlyphs.h; auto by default): the button pictures the game shows. Only for
// a title with a recipe (PPSA38500 01.002.001). Live when the run started with them on; otherwise at the next start.
struct PadPromptChoice {
	const char* value;
	const char* label;
};
constexpr PadPromptChoice kPadPrompts[] = {{"0", "Off"},   {"auto", "Auto"}, {"ps", "DualSense"}, {"xbox", "Xbox"},
                                           {"steam", "Steam Controller"}, {"switch", "Switch Pro"}};

void StepPadPrompts(int at) {
	if (at < 0 || at >= static_cast<int>(std::size(kPadPrompts))) return;
	Loader::PadGlyphs::SetChoice(Loader::PadGlyphs::ParseChoice(kPadPrompts[at].value));
	g_pad_prompts_set.store(true);
	SaveMenuChoice();
}

void V2PadPromptsRow(V2Page& p) {
	if (!Loader::PadGlyphs::TitleSupported()) return;
	const auto        info = Loader::PadGlyphs::State();
	const std::string cur  = Loader::PadGlyphs::ChoiceValue(Loader::PadGlyphs::CurrentChoice());
	int               at   = 0;
	for (int i = 0; i < static_cast<int>(std::size(kPadPrompts)); i++) {
		if (cur == kPadPrompts[i].value) at = i;
	}
	V2Row r;
	r.label = "Controller prompts";
	r.value = kPadPrompts[at].label;
	V2Sides(r, at, static_cast<int>(std::size(kPadPrompts)));
	r.step  = [at](int d) { StepPadPrompts(at + d); };
	r.reset = [] { StepPadPrompts(0); };
	if (info.status == -1) {
		r.enabled = false;
		r.desc    = info.message + ".";
	} else {
		r.next = Loader::PadGlyphs::NeedsRestart();
		r.desc = "The button pictures in the game's prompts and menus. Auto (the default) follows player 1's controller: "
		         "a DualSense gets the game's own; the others keep one set; Off leaves the game's own. Xbox, Steam "
		         "Controller and Switch Pro pictures come from your Steam install.";
	}
	p.rows.push_back(std::move(r));
}

void V2ControllerRows(V2Page& p, const MenuState& state) {
	const PadRows rows = ReadPadRows();
	for (int i = 0; i < rows.n; i++) {
		const auto& e = rows.pads[static_cast<size_t>(i)];
		V2Row       r;
		char        detail[48];
		if (e.battery >= 0) {
			std::snprintf(detail, sizeof(detail), "%s, %d%%", e.wireless ? "Wireless" : "USB", e.battery);
		} else {
			std::snprintf(detail, sizeof(detail), "%s", e.wireless ? "Wireless" : "USB");
		}
		r.label     = e.name;
		r.detail    = detail;
		r.value     = e.player >= 0 ? "Player " + std::to_string(e.player + 1) : std::string("None");
		r.can_left  = true;
		r.can_right = true;
		r.submenu   = true;
		r.desc      = "Left / Right: the player. Cross: its settings.";
		r.step      = [i](int d) { ActivateControllers(i, d); };
		const int id  = e.id;
		const int tab = state.tab;
		r.activate    = [id, tab] {
            MenuState s;
            s.page      = Page::Pad;
            s.pad       = id;
            s.all_games = Profiles::Title().empty();
            s.tab       = tab;
            SetState(s);
		};
		p.rows.push_back(std::move(r));
	}
	if (Vr::OpenXrConnected()) {
		const bool  left = Vr::OpenXrGetController(0).connected, right = Vr::OpenXrGetController(1).connected;
		const bool  sense = Libs::Controller::PadVrPortsOpen();
		V2Row       r;
		r.label  = "VR controllers";
		r.detail = left && right ? "Headset, left and right" : left ? "Headset, left only" : right ? "Headset, right only" : "Headset";
		r.value  = left || right ? "Player 1" : "Switched off";
		r.desc   = !left && !right ? "Controllers off."
		           : sense          ? "As Sense controllers."
		                            : "As a normal pad.";
		r.submenu  = true;
		r.activate = [tab = state.tab] {
			MenuState s;
			s.page      = Page::Pad;
			s.pad       = Libs::Controller::HEADSET_PAD_ID;
			s.all_games = Profiles::Title().empty();
			s.tab       = tab;
			SetState(s);
		};
		p.rows.push_back(std::move(r));
	}
	const int keyboard = Libs::Controller::KeyboardPlayerSetting();
	V2Row     kb;
	kb.label     = "Keyboard";
	kb.value     = keyboard == 0 ? std::string("Shared with player 1") : "Player " + std::to_string(keyboard);
	kb.can_left  = true;
	kb.can_right = true;
	kb.desc      = "The player the keyboard controls.";
	const int at = rows.Keyboard();
	kb.step      = [at](int d) { ActivateControllers(at, d); };
	p.rows.push_back(std::move(kb));
	for (int player = 1; player < Config::MAX_PLAYERS; player++) { // a player whose controller is off keeps its place
		if (!Libs::Controller::HasPlayerJoined(player) || Libs::Controller::IsPlayerConnected(player)) continue;
		V2Row r;
		r.label    = "Player " + std::to_string(player + 1);
		r.value    = "Controller off";
		r.desc     = "Switched on again, a controller takes this place. Cross: the player leaves the game.";
		r.activate = [player] { Libs::Controller::PlayerLeave(player); };
		p.rows.push_back(std::move(r));
	}
	if (Libs::Controller::PadsJoin()) p.status.emplace_back("Another controller joins with its PS button.");
	V2PadPromptsRow(p);
}

// A number row's value in words: `percent` as the profile has it, -1 without a line.
std::string PadNumberText(PadRow row, const std::string& kind, int percent) {
	if (percent < 0) {
		switch (row) {
			case PadRow::Click:
			case PadRow::TriggerEnd: return "Default (100%)";
			case PadRow::Light: return "Default (Bright)";
			case PadRow::StickZone:
			case PadRow::TriggerStart: return "Default (Off)";
			default: break;
		}
		const auto setting = row == PadRow::Triggers  ? Libs::Controller::Setting::TriggerEffectIntensity
		                     : row == PadRow::Speaker ? Libs::Controller::Setting::SpeakerVolume
		                                              : Libs::Controller::Setting::VibrationIntensity;
		return "Default (" + std::to_string(std::lround(Libs::Controller::GetSettingScale(setting) * 100.0f)) + "%)";
	}
	if (row == PadRow::Light) {
		if (percent == PadShaping::kLightBright) return "Bright";
		if (percent == PadShaping::kLightMedium) return "Medium";
		if (percent == PadShaping::kLightDim) return "Dim";
	}
	if (percent == 0) return "Off";
	return std::to_string(percent * (row == PadRow::Vibration && kind == "steam" ? Profiles::kSteamVibrationShown : 1)) + "%";
}

void V2PadRows(V2Page& p, const MenuState& state) {
	const PadRows rows  = ReadPadRows();
	const auto*   e     = FindPad(rows, state.pad);
	const auto    kind  = Profiles::PadKind(state.pad);
	const bool    title = !state.all_games && !Profiles::Title().empty();
	p.title = e != nullptr ? e->name : "Controller";
	if (state.pad == Libs::Controller::HEADSET_PAD_ID) {
		p.title = "VR controllers";
		p.header.push_back("Settings apply to all " + Profiles::KindLabel(kind) + " and are kept.");
	} else if (e == nullptr) {
		p.header.emplace_back("Disconnected.");
	} else if (!kind.empty()) {
		p.header.push_back("Settings and mapping apply to all " + Profiles::KindLabel(kind) + " and are kept.");
	}
	for (const PadRow pr: PadPageRows(state.pad)) {
		if (pr == PadRow::Back) continue;
		V2Row r;
		r.step = [pr](int d) { StepPadRow(GetState(), pr, d); };
		switch (pr) {
			case PadRow::Scope:
				r.label     = "Applies to";
				r.value     = title ? "This game (" + Profiles::Title() + ")" : std::string("All games");
				r.can_left  = true;
				r.can_right = true;
				r.activate  = [pr] { StepPadRow(GetState(), pr, 0); };
				break;
			case PadRow::Player:
				r.label     = "Player";
				r.value     = e != nullptr && e->player >= 0 ? "Player " + std::to_string(e->player + 1) : std::string("None");
				r.can_left  = true;
				r.can_right = true;
				r.desc      = "Cross: make it player 1.";
				r.activate  = [pr] { StepPadRow(GetState(), pr, 0); };
				break;
			case PadRow::Vibration:
			case PadRow::Triggers:
			case PadRow::Speaker:
			case PadRow::Click:
			case PadRow::Light:
			case PadRow::StickZone:
			case PadRow::TriggerStart:
			case PadRow::TriggerEnd: {
				const auto* number   = NumberOf(pr);
				const auto  strength = number->strength;
				const int  own      = Profiles::StrengthPercentIn(state.pad, strength, title);
				const int  every    = title ? Profiles::StrengthPercentIn(state.pad, strength, false) : -1;
				const int  percent  = own >= 0 ? own : every;
				const int  stepped  = title ? Profiles::StrengthPercent(state.pad, strength) : Profiles::StrengthPercentIn(state.pad, strength, false);
				r.label = pr == PadRow::Vibration && kind == "steam" ? "Haptics strength" : number->label;
				r.value = (own < 0 && every >= 0 ? "All games: " : "") + PadNumberText(pr, kind, percent);
				if (pr == PadRow::StickZone) r.desc = "Ignored up to here.";
				if (pr == PadRow::TriggerStart) r.desc = "Ignored up to here.";
				if (pr == PadRow::TriggerEnd) r.desc = "Fully pulled from here.";
				V2Sides(r, V2IndexIn(number->steps, stepped), static_cast<int>(number->steps.size()));
				r.repeat = true;
				break;
			}
			case PadRow::GripSpeaker:
			case PadRow::Receiver: {
				constexpr int kSwitchSteps[] = {-1, 0, 1};
				const auto    option = pr == PadRow::GripSpeaker ? Profiles::Option::GripSpeaker : Profiles::Option::ReceiverMono;
				const int     own    = Profiles::OptionValueIn(state.pad, option, title);
				const int     all    = title ? Profiles::OptionValueIn(state.pad, option, false) : -1;
				const int     value  = own >= 0 ? own : all;
				const bool    from   = own < 0 && all >= 0;
				const int     stepped = title ? Profiles::OptionValue(state.pad, option) : Profiles::OptionValueIn(state.pad, option, false);
				if (pr == PadRow::GripSpeaker) {
					const bool on = Libs::Controller::SteamGrip::SpeakerEnabled(state.pad);
					r.label = "Speaker on grips";
					r.value = value < 0 ? (on ? "Default (On)" : "Default (Off)") : std::string(from ? "All games: " : "") + (value == 1 ? "On" : "Off");
				} else {
					const bool mono = Libs::Controller::SteamGrip::ReceiverMono(state.pad);
					r.label = "Receiver audio";
					r.value = value < 0 ? (mono ? "Default (8 kHz mono)" : "Default (4 kHz stereo)")
					                    : std::string(from ? "All games: " : "") + (value == 1 ? "8 kHz mono" : "4 kHz stereo");
				}
				V2Sides(r, V2IndexIn(kSwitchSteps, stepped), 3);
				break;
			}
			case PadRow::Mapping: {
				r.label    = "Button mapping";
				r.value    = Profiles::HasMapping(state.pad) ? "Changed" : "";
				r.submenu  = true;
				r.step     = nullptr;
				r.activate = [] {
					MenuState s = GetState();
					s.page      = Page::PadMapping;
					s.selected  = 0;
					SetState(s);
				};
				break;
			}
			case PadRow::Back: break;
		}
		p.rows.push_back(std::move(r));
	}
}

void V2MappingRows(V2Page& p, const MenuState& state) {
	const PadRows rows  = ReadPadRows();
	const auto*   e     = FindPad(rows, state.pad);
	const bool    title = !state.all_games;
	p.title = "Button mapping";
	p.header.push_back(std::string(e != nullptr ? e->name : "Controller") + ": every " + Profiles::KindLabel(Profiles::PadKind(state.pad)));
	for (const int m: MappingRows(state.pad)) {
		if (m == kBackRow) continue;
		V2Row r;
		r.desc = "Cross: choose from a list. Left / Right: the next one. L2 / R2 with a percentage: pulled that far. Saved at once.";
		if (m == kScopeRow) {
			r.label     = "Applies to";
			r.value     = title ? "This game (" + Profiles::Title() + ")" : std::string("All games");
			r.can_left  = true;
			r.can_right = true;
			r.step      = [m](int d) { StepMappingRow(GetState(), m, d); };
			r.activate  = [m] { StepMappingRow(GetState(), m, 0); };
		} else if (m == kResetRow) {
			r.label    = title ? "Reset this game's mapping" : "Reset the mapping for all games";
			r.activate = [m] { StepMappingRow(GetState(), m, 0); };
		} else {
			const char* source = Profiles::kSources[m].name;
			const auto  own    = Profiles::TargetIn(state.pad, source, title);
			if (!own.empty()) {
				r.value = TargetLabel(own);
			} else if (const auto shipped = title ? Profiles::ShippedTarget(state.pad, source) : std::string {}; !shipped.empty()) {
				r.value = "Game default: " + TargetLabel(shipped);
			} else if (const auto every = title ? Profiles::TargetIn(state.pad, source, false) : std::string {}; !every.empty()) {
				r.value = "All games: " + TargetLabel(every);
			} else {
				r.value = DefaultLabel(state.pad, source);
			}
			if ((own.empty() ? Profiles::Target(state.pad, source) : own) == "GyroToggle" && HostInputPadHasGyro(state.pad)) {
				r.greyed = true;
				r.desc   = "No effect: this controller has a gyro of its own. " + r.desc;
			}
			r.label = Profiles::kSources[m].label;
			V2Sides(r, own.empty() ? 0 : TargetIndex(own), Profiles::kTargetCount);
			r.step     = [m](int d) { StepMappingRow(GetState(), m, d); };
			r.submenu  = true;
			r.activate = [m, at = own.empty() ? 0 : std::max(TargetIndex(own), 0)] { // Cross: every choice at once
				MenuState s = GetState();
				s.page      = Page::PadPick;
				s.ret       = s.selected;
				s.source    = m;
				s.selected  = at;
				SetState(s);
			};
		}
		p.rows.push_back(std::move(r));
	}
}

// The button picker (Cross on a mapping row): Profiles::kTargets as a grid of 4 columns, in the table's order (Default,
// Nothing, the face buttons, shoulders, L2 / R2 with their pulls, sticks and Options / touchpad, the d-pad, the gyro
// toggle), so any choice is at most 2 + 3 presses away instead of up to 24. The current choice is marked; Cross saves and goes back.
constexpr int kPickColumns = 4;
void V2PickRows(V2Page& p, const MenuState& state) {
	const bool title = !state.all_games;
	if (state.source < 0 || state.source >= Profiles::kSourceCount) return;
	const char* source = Profiles::kSources[state.source].name;
	const int   cur    = std::max(TargetIndex(Profiles::TargetIn(state.pad, source, title)), 0);
	p.title = std::string(Profiles::kSources[state.source].label) + " does";
	p.header.push_back(title ? "This game (" + Profiles::Title() + ")" : std::string("All games"));
	p.grid = kPickColumns;
	for (int i = 0; i < Profiles::kTargetCount; i++) {
		V2Row r;
		r.label    = Profiles::kTargets[i].label;
		r.staged   = i == cur; // (drawn as the current choice)
		r.activate = [i] {
			MenuState s = GetState();
			if (s.source >= 0 && s.source < Profiles::kSourceCount) {
				Profiles::SetTarget(s.pad, Profiles::kSources[s.source].name, !s.all_games, Profiles::kTargets[i].target);
			}
			SetState({Page::PadMapping, s.ret, s.pad, s.all_games, s.tab});
		};
		p.rows.push_back(std::move(r));
	}
}

void V2PatchRows(V2Page& p) {
	const auto cheats = Loader::GamePatch::ListCheats();
	if (cheats.empty()) p.header.push_back(Loader::GamePatch::CheatStatus());
	const std::string message = CheatMessage();
	for (size_t i = 0; i < cheats.size(); i++) {
		const auto& c = cheats[i];
		V2Row       r;
		r.label    = c.name;
		const bool refused = c.enabled && !c.applied && !c.refused.empty();
		r.value    = refused                  ? "Not applied"
		             : c.applied != c.enabled ? (c.enabled ? "On at next start" : "Off at next start")
		             : c.live               ? (c.enabled ? "On (live)" : "Off (live)")
		                                    : (c.applied ? "On" : "Off");
		r.next     = c.applied != c.enabled && !refused;
		r.desc     = !message.empty() ? message : refused ? c.refused : std::string("Patches marked live change at once. The others need a restart.");
		r.activate = [i] { SetCheatMessage(Loader::GamePatch::ToggleCheat(i).message); };
		p.rows.push_back(std::move(r));
	}
}

void V2OverlayRows(V2Page& p) {
	const int mode = PerformanceOverlayMode();
	V2Row     r;
	r.label     = "Performance overlay";
	r.value     = MonitoringLabel(mode);
	r.can_left  = mode > 0;
	r.can_right = mode < 4;
	r.desc      = "Bar: one line with CPU, GPU, memory and the time. Compact: also a frame-time graph. Full: everything.";
	r.step      = [](int d) { StepMonitoring(d); };
	r.reset     = [] { SetPerformanceOverlayMode(0); g_revision.fetch_add(1, std::memory_order_acq_rel); };
	p.rows.push_back(std::move(r));
}

constexpr const char* kTrophyGradeNames[] = {"", "Platinum", "Gold", "Silver", "Bronze"};

// The Trophies page: earned ones first (newest first), then the rest in the game's order; a hidden trophy not earned
// yet shows neither its name nor its icon.
void V2TrophyRows(V2Page& p) {
	const auto t = V2TrophiesNow();
	p.title      = "Trophies";
	if (!t) {
		p.header.emplace_back("The game has not loaded its trophies.");
		return;
	}
	p.header.push_back(std::to_string(t->earned) + " of " + std::to_string(t->total) + " earned \xc2\xb7 " +
	                   std::to_string(t->percent) + " %");
	std::string grades;
	for (int g = 1; g <= 4; g++) {
		if (t->total_grade[static_cast<size_t>(g)] == 0) continue;
		if (!grades.empty()) grades += " \xc2\xb7 ";
		grades += std::string(kTrophyGradeNames[g]) + " " + std::to_string(t->earned_grade[static_cast<size_t>(g)]) + "/" +
		          std::to_string(t->total_grade[static_cast<size_t>(g)]);
	}
	if (!grades.empty()) p.header.push_back(grades);
	std::vector<const LibNpTrophy2::TrophyListEntry*> order;
	for (const auto& e: t->entries) order.push_back(&e);
	std::stable_sort(order.begin(), order.end(), [](const auto* a, const auto* b) {
		if (a->unlocked != b->unlocked) return a->unlocked;
		return a->unlocked && a->unlocked_at > b->unlocked_at;
	});
	for (const auto* e: order) {
		const bool secret = e->hidden && !e->unlocked;
		V2Row      r;
		r.grade  = std::clamp(e->grade, 1, 4);
		r.image  = e->has_icon && !secret ? e->id : -1;
		r.dim    = !e->unlocked;
		r.label  = secret ? std::string("Hidden trophy") : e->name;
		r.detail = secret ? std::string() : e->description;
		if (e->unlocked) {
			r.value = "Earned";
		} else if (e->target && *e->target > 0) {
			const uint64_t v = std::min(e->progress.value_or(0), *e->target);
			r.value          = std::to_string(v) + " / " + std::to_string(*e->target);
			r.bar            = static_cast<float>(static_cast<double>(v) / static_cast<double>(*e->target));
		}
		r.desc = std::string(kTrophyGradeNames[r.grade]) + " trophy. " +
		         (secret ? std::string("Its name and description show once it is earned.") : e->description);
		if (e->unlocked && e->unlocked_at > 0) {
			const time_t secs = static_cast<time_t>(e->unlocked_at / 1000000ull);
			tm           lt {};
			char         when[64];
			if (localtime_r(&secs, &lt) != nullptr && std::strftime(when, sizeof(when), "%d %b %Y, %H:%M", &lt) > 0) {
				r.desc += std::string(" Earned ") + when + ".";
			}
		}
		p.rows.push_back(std::move(r));
	}
}

// ---- the System tab: the Decky plugin Kyty ships (graphics/presentation/deckyBundle.h) ----
// Shown when Kyty ships the plugin (KYTY_MENU_DECKY_ROW=0 hides it). Cross on a row asks "After the game / Now /
// Cancel" (Page::DeckyAsk); nothing is installed before that.
void V2DeckyAsk(int what) {
	MenuState s;
	s.page     = Page::DeckyAsk;
	s.selected = 0; // After the game
	s.tab      = static_cast<int>(V2Tab::System);
	s.what     = what;
	SetState(s);
}

void SetMenuPauseRow(bool on) {
	if (MenuPause::On() == on) return;
	MenuPause::Set(on); // (the window marks the pad samples on this same input event)
	if (!MenuEveryGame::Set(MenuEveryGame::FileFor(std::getenv("KYTY_MENU_SETTINGS")), "KYTY_MENU_PAUSE", on,
	                        MenuPause::kDefault)) {
		Common::Live::Stat("[menu] pause row: env-default could not be written; the choice holds for this run only");
	}
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

void SetHeadphonesRow(bool on) {
	if (Libs::Audio::Headphones::On() == on) return;
	Libs::Audio::Headphones::Set(on);
	Common::Live::Stat(on ? "[audio-api] headphones row: main-output ports now answer output 0x40 (headphones)"
	                      : "[audio-api] headphones row: main-output ports now answer output 1 again");
	if (!MenuEveryGame::Set(MenuEveryGame::FileFor(std::getenv("KYTY_MENU_SETTINGS")), "KYTY_AUDIO_HEADPHONES", on, false)) {
		Common::Live::Stat("[menu] headphones row: env-default could not be written; the choice holds for this run only");
	}
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}


// The Adjust HDR page (Console tab; BC250 gaps.md G86): the console's three adjustment screens. Each of the first three
// rows shows a test pattern at exact PQ codes (DrawGameMenuV2, V2HdrPattern) and steps the level of its symbol; the
// player lowers it until the symbol can barely be seen. Save keeps the three values for every game
// (libs/hdrCalibrationStore.h) and answers them to this game from its next call.
namespace HdrCal = Libs::SystemService::HdrCalibration;
struct HdrAdjustState {
	int peak = 0x2ff, frame = 0x2cf, min = 0; // 10-bit PQ codes
};
HdrAdjustState g_hdr_adjust;
constexpr int  kHdrCodeLow = 520 /* 100 nits */, kHdrMinHigh = 153 /* 1 nit */;

void V2OpenHdrAdjust() {
	const HdrCal::Luminance now = HdrCal::Store::Current();
	g_hdr_adjust.peak  = std::clamp(static_cast<int>(HdrCal::PqCodeOfNits(now.peak)), kHdrCodeLow, 1023);
	g_hdr_adjust.frame = std::clamp(static_cast<int>(HdrCal::PqCodeOfNits(now.frame)), kHdrCodeLow, g_hdr_adjust.peak);
	g_hdr_adjust.min   = std::clamp(static_cast<int>(HdrCal::PqCodeOfNits(now.min)), 0, kHdrMinHigh);
	MenuState s;
	s.page = Page::HdrAdjust;
	s.tab  = static_cast<int>(V2Tab::Console);
	SetState(s);
}

void V2HdrRows(V2Page& p) {
	p.title = "Adjust HDR";
	const bool hdr    = PresentationHdr();
	const bool pinned = HdrCal::Store::PinnedBySettings();
	if (!hdr) p.warn.emplace_back("The picture is SDR now: the patterns need HDR output.");
	if (pinned) p.warn.emplace_back("HDR values set in Decky (Flags, GPU) are used instead of what you save here.");
	const auto bump = [] { g_revision.fetch_add(1, std::memory_order_acq_rel); };
	const auto nits = [](int code, const char* fmt) {
		char text[32];
		std::snprintf(text, sizeof(text), fmt, HdrCal::NitsOfPqCode(static_cast<unsigned>(code)));
		return std::string(text);
	};
	struct Level {
		const char* label;
		int*        code;
		int         low, high, step;
		const char* fmt;
		const char* desc;
	};
	const Level levels[] = {
	    {"Peak brightness", &g_hdr_adjust.peak, kHdrCodeLow, 1023, 4, "%.0f nits",
	     "Lower it until the symbol in the bright box can barely be seen, then one step back up."},
	    {"Full-screen brightness", &g_hdr_adjust.frame, kHdrCodeLow, 1023, 4, "%.0f nits",
	     "The same with the whole screen bright: until the symbol can barely be seen."},
	    {"Black level", &g_hdr_adjust.min, 0, kHdrMinHigh, 2, "%.3f nits", "Lower it until the symbol on black can barely be seen."},
	};
	for (const Level& l: levels) {
		V2Row r;
		r.label     = l.label;
		r.value     = nits(*l.code, l.fmt);
		r.can_left  = hdr && *l.code > l.low;
		r.can_right = hdr && *l.code < l.high;
		r.repeat    = true;
		r.enabled   = hdr;
		r.desc      = hdr ? l.desc : "The picture is SDR now: the patterns need HDR output.";
		r.step      = [l, bump](int d) {
			*l.code = std::clamp(*l.code + (d < 0 ? -l.step : l.step), l.low, l.high);
			bump();
		};
		p.rows.push_back(std::move(r));
	}
	const auto done = [](const HdrCal::Luminance& l, const char* what) {
		HdrCal::Store::SetLive(l);
		char line[200];
		std::snprintf(line, sizeof(line), "[hdr] Adjust HDR page: %s: peak %.2f, full frame %.2f, minimum %.4f nits", what,
		              static_cast<double>(l.peak), static_cast<double>(l.frame), static_cast<double>(l.min));
		Common::Live::Stat(line);
		SetState(V2SettingsState(static_cast<int>(V2Tab::Console)));
	};
	V2Row save;
	save.label    = "Save";
	save.enabled  = hdr;
	save.desc     = hdr ? "Kept for every game. A game that asks only at its start uses it from the next start."
	                    : "The picture is SDR now: the patterns need HDR output.";
	save.activate = [done] {
		HdrCal::Luminance l;
		l.peak  = static_cast<float>(HdrCal::NitsOfPqCode(static_cast<unsigned>(g_hdr_adjust.peak)));
		l.frame = static_cast<float>(HdrCal::NitsOfPqCode(static_cast<unsigned>(std::min(g_hdr_adjust.frame, g_hdr_adjust.peak))));
		l.min   = static_cast<float>(HdrCal::NitsOfPqCode(static_cast<unsigned>(g_hdr_adjust.min)));
		l.set   = true;
		if (!HdrCal::Store::Save(HdrCal::Store::FileFor(std::getenv("KYTY_MENU_SETTINGS")), l)) {
			Common::Live::Stat("[hdr] Adjust HDR page: the file could not be written; the values hold for this run only");
		}
		done(l, "saved");
	};
	p.rows.push_back(std::move(save));
	V2Row def;
	def.label    = "Back to the default";
	def.desc     = "Removes what was saved. Games get the console's standard values again.";
	def.activate = [done] {
		HdrCal::Store::Remove(HdrCal::Store::FileFor(std::getenv("KYTY_MENU_SETTINGS")));
		done(HdrCal::Luminance {}, "back to the default");
	};
	p.rows.push_back(std::move(def));
}

// The page's test pattern for its focused row, on the background list (under the panel): everything at exact PQ codes
// through the overlay shader's raw path (gpu_video_out_overlay.frag). Peak: a bright box (10000 nits; the display
// shows its brightest) on black, the symbol inside at the row's level. Full screen: the same with the whole screen
// bright. Black level: the symbol on black. The panel covers the left part, so the pattern sits in the right half.
void V2HdrPattern(const ImVec2& display, int row) {
	if (row < 0 || row > 2 || !PresentationHdr()) return;
	auto*        bg = ImGui::GetBackgroundDrawList();
	const TvOnly mark(bg); // (the codes are for the TV)
	const auto   raw = [bg](ImVec2 a, ImVec2 b, int code) {
		bg->PrimReserve(6, 4);
		bg->PrimRectUV(a, b, {8.0f, 8.0f}, {8.0f, 8.0f}, IM_COL32(code >> 2, code & 3, 0, 255));
	};
	const int    level = row == 0 ? g_hdr_adjust.peak : row == 1 ? g_hdr_adjust.frame : g_hdr_adjust.min;
	const ImVec2 c(display.x * 0.74f, display.y * 0.5f);
	const float  u = display.y * 0.045f; // the symbol's unit
	raw({0.0f, 0.0f}, display, row == 1 ? 1023 : 0);
	if (row == 0) {
		const float half = std::sqrt(display.x * display.y * 0.10f) * 0.5f; // a box of a tenth of the screen
		raw({c.x - half, c.y - half}, {c.x + half, c.y + half}, 1023);
	}
	// The symbol: a square frame with a square in its middle.
	raw({c.x - 3.0f * u, c.y - 3.0f * u}, {c.x + 3.0f * u, c.y - 2.0f * u}, level);
	raw({c.x - 3.0f * u, c.y + 2.0f * u}, {c.x + 3.0f * u, c.y + 3.0f * u}, level);
	raw({c.x - 3.0f * u, c.y - 2.0f * u}, {c.x - 2.0f * u, c.y + 2.0f * u}, level);
	raw({c.x + 2.0f * u, c.y - 2.0f * u}, {c.x + 3.0f * u, c.y + 2.0f * u}, level);
	raw({c.x - u, c.y - u}, {c.x + u, c.y + u}, level);
}

// VR headset: whether this game finds one (menuVr.h). Only for a game that supports VR, has the headset's library in one
// of its modules, was started for a headset or has the setting already.
void V2VrHeadsetRow(V2Page& p) {
	const auto file   = MenuVr::FileFor(std::getenv("KYTY_MENU_SETTINGS"));
	const auto chosen = MenuVr::Read(file);
	const bool live   = Config::VrEnabled();
	if (!live && (file.empty() || (chosen == MenuVr::Choice::None && !Loader::TitleUsesHeadset()))) return;
	const auto now = VrState(file);
	const auto set = [file, live](bool automatic) {
		if (live) Vr::OpenXrSwitch(automatic);
		if (!file.empty() && !MenuVr::Write(file, automatic)) {
			Common::Live::Stat("[menu] VR headset row: the file could not be written");
		}
		g_revision.fetch_add(1, std::memory_order_acq_rel);
	};
	V2Row v;
	v.label     = "VR headset";
	v.value     = now.automatic ? "Automatic" : "Off";
	v.can_left  = now.automatic;
	v.can_right = !now.automatic;
	v.next      = !live && now.waits;
	v.desc      = "In the headset if connected, else on the TV.";
	if (live && now.waits) {
		v.desc = now.automatic ? "From the next start: Off." : "From the next start: Automatic.";
	} else if (!live && !VrStart().link) {
		v.desc = "KytyLink is off.";
	}
	v.step     = [now, set](int d) { set(d > 0 ? true : d < 0 ? false : !now.automatic); };
	v.activate = [now, set] { set(!now.automatic); };
	v.reset    = [set] { set(MenuVr::IsAutomatic(MenuVr::Choice::None, Loader::TitleSupportsVr())); };
	p.rows.push_back(std::move(v));
}

// KytyLink is switched in the Decky plugin, for the whole system: here only what became of it, when it was to be open.
void V2KytyLinkRow(V2Page& p) {
	if (const auto link = Vr::OpenXrLinkStatus(); link.kind != Vr::LinkStatus::Kind::NotAsked) {
		V2Row k;
		k.label   = "KytyLink";
		k.enabled = link.kind != Vr::LinkStatus::Kind::NotRunning;
		k.value   = !k.enabled ? "Not running" : link.kind != Vr::LinkStatus::Kind::Connected ? "Ready" : link.text.empty() ? "Connected" : "Connected: " + link.text;
		k.desc    = link.kind == Vr::LinkStatus::Kind::Connected ? "" : k.enabled ? "Waiting for the app." : link.text;
		p.rows.push_back(std::move(k));
	}
}

// The Console tab mixes rows kept for this game with rows for every game: a heading over each group says which.
void V2ConsoleRows(V2Page& p) {
	const auto heading = [&p](const char* label) {
		V2Row h;
		h.label   = label;
		h.heading = true;
		p.rows.push_back(std::move(h));
	};
	// A row for every game that this game's own env file sets (the run script's KYTY_EVERY_GAME_OVERRIDDEN): greyed.
	const auto overridden = [](V2Row& r, const char* name) {
		if (!MenuEveryGame::Overridden(std::getenv("KYTY_EVERY_GAME_OVERRIDDEN"), name)) return;
		r.enabled   = false;
		r.can_left  = false;
		r.can_right = false;
		r.desc      = "Set for this game in Decky, Flags. Change it there.";
	};
	const auto file = MenuLanguage::FileFor(std::getenv("KYTY_MENU_SETTINGS"));
	if (!file.empty() || Config::VrEnabled()) {
		heading("This game");
	}
	// Language: the console language this game runs in (menuLanguage.h). The game reads it once: next start.
	if (!file.empty()) {
		const int n       = static_cast<int>(MenuLanguage::kLanguages.size());
		const int chosen  = MenuLanguage::Read(file); // -1: Default
		const int running = static_cast<int>(Config::GetConsoleLanguage());
		const std::string now = running >= 0 && running < n ? std::string(MenuLanguage::kLanguages[static_cast<size_t>(running)].name) : "?";
		auto set = [file](int index) {
			if (!MenuLanguage::Write(file, index)) {
				Common::Live::Stat("[menu] language row: the language file could not be written");
			}
			g_revision.fetch_add(1, std::memory_order_acq_rel);
		};
		V2Row l;
		l.label     = "Language";
		l.value     = chosen < 0 ? "Default" : std::string(MenuLanguage::kLanguages[static_cast<size_t>(chosen)].name);
		l.can_left  = chosen >= 0;
		l.can_right = chosen < n - 1;
		l.repeat    = true;
		l.next      = chosen >= 0 && chosen != running;
		l.desc      = "The console language the game is told. Running now: " + now + ".";
		l.step      = [set, chosen, n](int d) { set(std::clamp(chosen + (d < 0 ? -1 : 1), -1, n - 1)); };
		l.reset     = [set] { set(-1); };
		p.rows.push_back(std::move(l));
	}
	V2VrHeadsetRow(p);
	heading("All games");
	const bool on = MenuPause::On();
	V2Row      r;
	r.label     = "Pause in menu";
	r.value     = on ? "On" : "Off";
	r.can_left  = on;
	r.can_right = !on;
	r.desc      = "While this menu is open the game is told the console's menu covers it, as on a PS5. A game that checks "
	              "this pauses itself.";
	r.step      = [on](int d) { SetMenuPauseRow(d > 0 ? true : d < 0 ? false : !on); };
	r.activate  = [on] { SetMenuPauseRow(!on); };
	r.reset     = [] { SetMenuPauseRow(MenuPause::kDefault); };
	overridden(r, "KYTY_MENU_PAUSE");
	p.rows.push_back(std::move(r));
	{
		const bool hp = Libs::Audio::Headphones::On();
		V2Row      h;
		h.label     = "Headphones";
		h.value     = hp ? "On" : "Off";
		h.can_left  = hp;
		h.can_right = !hp;
		h.desc      = "The game is told its sound plays on headphones. A game with a headphone mix may switch to it; the "
		              "output stays the same.";
		h.step      = [hp](int d) { SetHeadphonesRow(d > 0 ? true : d < 0 ? false : !hp); };
		h.activate  = [hp] { SetHeadphonesRow(!hp); };
		h.reset     = [] { SetHeadphonesRow(false); };
		overridden(h, "KYTY_AUDIO_HEADPHONES");
		p.rows.push_back(std::move(h));
	}
	V2KytyLinkRow(p);
	if (Config::VrEnabled()) { // (a headset can only come to a game that was started for one)
		const bool both  = Libs::Audio::Tap::PlaysHereToo();
		const auto sound = [](bool on) {
			Libs::Audio::Tap::PlayHereToo(on);
			g_revision.fetch_add(1, std::memory_order_acq_rel);
		};
		V2Row t;
		t.label     = "TV sound in VR";
		t.value     = both ? "On" : "Off";
		t.can_left  = both;
		t.can_right = !both;
		t.desc      = "Play sound on the TV, too.";
		t.step      = [both, sound](int d) { sound(d > 0 ? true : d < 0 ? false : !both); };
		t.activate  = [both, sound] { sound(!both); };
		t.reset     = [sound] { sound(false); };
		p.rows.push_back(std::move(t));
	}
	// User name: Kyty's own, the Steam name, or the name typed in the Decky plugin (menuUserName.h). Every game; the
	// run script reads the choice at start.
	if (const auto folder = MenuUserName::FolderFor(std::getenv("KYTY_MENU_SETTINGS")); !folder.empty()) {
		using Mode = MenuUserName::Mode;
		const MenuUserName::State s = MenuUserName::Read(folder);
		static const Mode         at_start = s.mode; // (the first time the tab is built: what this run started with)
		const int  at   = static_cast<int>(s.mode);
		const int  last = s.custom.empty() ? 1 : 2; // (Custom only once a name was typed)
		auto       set  = [folder](int to) {
			if (!MenuUserName::Set(folder, static_cast<Mode>(to))) {
				Common::Live::Stat("[menu] user name row: the user name files could not be changed");
			}
			g_revision.fetch_add(1, std::memory_order_acq_rel);
		};
		V2Row u;
		u.label     = "User name";
		u.value     = s.mode == Mode::Custom ? s.custom : s.mode == Mode::Steam ? "Steam name" : "Kyty";
		u.can_left  = at > 0;
		u.can_right = at < last;
		u.next      = s.mode != at_start;
		u.desc      = "The PS5 user name games are told. Running now: " + Config::GetUserName() + "." +
		              (s.custom.empty() ? " A name of your own is typed in the Decky plugin." : "");
		u.step      = [set, at, last](int d) { set(std::clamp(at + (d < 0 ? -1 : 1), 0, last)); };
		u.reset     = [set] { set(0); };
		p.rows.push_back(std::move(u));
	}
	{
		const HdrCal::Luminance now = HdrCal::Store::Current();
		const bool              hdr = PresentationHdr();
		V2Row a;
		a.label    = "Adjust HDR";
		a.value    = now.set ? "Adjusted" : "Default"; // (the numbers are on the page, each with its label)
		a.submenu  = true;
		a.enabled  = hdr;
		a.desc     = hdr ? "Tells games how bright and how dark this display goes, as the console's HDR adjustment does."
		                 : "The picture is SDR now. Adjust HDR needs HDR output.";
		a.activate = [] { V2OpenHdrAdjust(); };
		p.rows.push_back(std::move(a));
	}
}

void V2SystemRows(V2Page& p) {
	namespace DB     = DeckyBundle;
	const DB::Status s = DB::Get();
	const bool       running = s.job == DB::Job::Running;
	if (s.state != DB::State::NoDecky) {
		p.header.push_back(s.decky_version.empty() ? std::string("Decky Loader") : "Decky Loader " + s.decky_version);
	}
	V2Row r;
	r.label  = "Decky plugin";
	r.detail = "installed: " + (s.state == DB::State::NotInstalled || s.state == DB::State::NoDecky ? std::string("none") : s.installed) +
	           "  \xc2\xb7  shipped: " + s.shipped;
	switch (s.state) {
		case DB::State::NoDecky:
			r.value   = "No Decky";
			r.enabled = false;
			r.desc    = "Decky Loader is not installed. Once it is, the plugin Kyty ships can be installed here.";
			break;
		case DB::State::NotInstalled:
			r.value = "Install";
			r.desc  = "Kyty ships its Decky plugin (" + s.shipped + "). Cross: install it into Decky Loader.";
			break;
		case DB::State::Same:
			r.value = "Up to date";
			r.desc  = "The installed plugin is the one this Kyty ships (" + s.shipped + "). Cross: install it again.";
			break;
		case DB::State::Older:
			r.value = "Update";
			r.desc  = "Installed: " + s.installed + ", this Kyty ships " + s.shipped + ". Cross: update (a copy of the installed one is kept).";
			break;
		case DB::State::Newer:
			r.value = "Newer installed";
			r.desc  = "The installed plugin (" + s.installed + ") is newer than the one this Kyty ships (" + s.shipped +
			         "). Cross: replace it anyway (a copy is kept).";
			break;
		case DB::State::Differs:
			r.value = "Differs";
			r.desc  = "The installed plugin (" + s.installed + ") is not the one this Kyty ships (" + s.shipped +
			         "): another build, or changed by hand. Cross: replace it (a copy is kept).";
			break;
	}
	if (!s.pending.empty() && r.enabled) r.value = "After the game";
	if (running) {
		r.value   = s.job_what == "restore" ? "Restoring\xe2\x80\xa6" : "Installing\xe2\x80\xa6";
		r.enabled = false;
		r.desc    = "Decky is installing the plugin.";
	}
	if (r.enabled) r.activate = [] { V2DeckyAsk(0); };
	p.rows.push_back(std::move(r));
	if (s.has_backup && s.state != DB::State::NoDecky) {
		V2Row b;
		b.label   = "Restore previous plugin";
		b.detail  = "copy of " + s.backup;
		b.enabled = !running;
		b.desc    = running ? std::string("Decky is installing the plugin.")
		                    : "Installs the copy made before the last install (" + s.backup + "). The plugin it replaces becomes the copy.";
		if (b.enabled) b.activate = [] { V2DeckyAsk(1); };
		p.rows.push_back(std::move(b));
	}
	if (!s.pending.empty() && !running) {
		V2Row c;
		c.label    = s.pending == "restore" ? "Cancel the planned restore" : "Cancel the planned install";
		c.desc     = "Nothing is installed when the game ends.";
		c.activate = [] { DeckyBundle::CancelRequest(); };
		p.rows.push_back(std::move(c));
		p.status.push_back(s.pending == "restore" ? "The previous plugin is restored when the game ends."
		                                          : "The plugin is installed when the game ends.");
	}
	switch (s.job) {
		case DB::Job::Running: p.status.push_back(s.job_what == "restore" ? "Restoring the previous plugin\xe2\x80\xa6" : "Installing the plugin\xe2\x80\xa6"); break;
		case DB::Job::Done: p.status.push_back("Decky plugin, " + s.job_time + ": " + s.job_text); break;
		case DB::Job::Failed: p.warn.push_back("Decky plugin, " + s.job_time + ": " + s.job_text); break;
		case DB::Job::Stopped: p.warn.emplace_back("The plugin installer stopped before it finished. Cross on Decky plugin tries again."); break;
		case DB::Job::None: break;
	}
}

// The focused row of a page: the selected one, or the next row below it that can take the focus when that is a group
// heading (a tab whose first row is one). -1: no rows.
int V2FocusRow(const V2Page& p, int selected) {
	const int n = static_cast<int>(p.rows.size());
	if (n <= 0) return -1;
	int at = std::clamp(selected, 0, n - 1);
	for (int i = 0; i < n && p.rows[static_cast<size_t>(at)].heading; i++) at = (at + 1) % n;
	return at;
}

V2Page V2Build(const MenuState& state) {
	V2Page p;
	switch (state.page) {
		case Page::Main:
			// The game, its title ID and version, the time; then the emulator's build.
			if (const auto& t = RunningTitle(); !t.name.empty()) {
				p.title = t.name;
				if (!t.id.empty()) p.header.push_back(t.id + "  \xc2\xb7  v" + (t.version.empty() ? std::string("?") : t.version));
			} else {
				p.title = "KytyPS5-Native";
			}
			p.clock = ClockNow();
			if (const char* b = KytyBuildInfo(); b != nullptr && b[0] != '\0') {
				p.header.push_back(p.title == "KytyPS5-Native" ? std::string(b) : "KytyPS5-Native " + std::string(b));
			}
			for (const V2Main m: V2MainRows()) {
				if (m == V2Main::Overlay) { // Left / Right from the first page, as before the rework
					V2OverlayRows(p);
					continue;
				}
				V2Row r;
				if (m == V2Main::Resume) {
					r.label    = "Resume";
					r.activate = [] {
						if (!V2AskRestart({})) SetState({});
					};
				} else if (m == V2Main::Settings) {
					r.label    = "Settings";
					r.submenu  = true;
					r.desc     = DeckyBundle::Available() ? "Graphics, picture, in-game settings, controllers, patches, the Decky plugin."
					                                      : "Graphics, picture, in-game settings, controllers, patches.";
					r.activate = [] {
						// Scale on a mapped table: the game's graphics mode may have changed since the last probe.
						if (RrWhich() == RrBackend::Table && RrLive(RrBackend::Table)) NativeUpscaler::RenderResolutionReprobe();
						Loader::GraphicsSettings::RefreshReadbackNow(); // the In-game tab: read at the next flip
						SetState(V2SettingsState(g_v2_tab));
					};
				} else if (m == V2Main::Trophies) {
					const auto t = V2TrophiesNow();
					r.label      = "Trophies";
					r.submenu    = true;
					r.value      = t ? std::to_string(t->earned) + " / " + std::to_string(t->total) : std::string();
					r.desc       = t ? "This game's trophies and your progress: " + std::to_string(t->percent) + " % complete." : std::string();
					r.activate   = [] { SetState({Page::Trophies, 0}); };
				} else if (m == V2Main::Restart) {
					const int n = NextStartChanges();
					r.label     = "Restart game";
					r.value     = n > 0 ? std::to_string(n) + (n == 1 ? " change" : " changes") : std::string();
					r.next      = n > 0;
					r.desc      = "The game closes and starts again with the choices marked \xe2\x86\xbb.";
					r.activate  = [] {
                        SetState({Page::ConfirmRestart, ConfirmCancel});
					};
				} else {
					r.label    = "Exit game";
					r.activate = [] {
						SetState({Page::ConfirmExit, ConfirmCancel});
					};
				}
				p.rows.push_back(std::move(r));
			}
			break;
		case Page::Settings: {
			p.tabs = true;
			switch (V2TabOf(state)) {
				case V2Tab::Graphics: V2GraphicsRows(p, state); break;
				case V2Tab::Picture: V2PictureRows(p); break;
				case V2Tab::Game: V2GameRows(p); break;
				case V2Tab::Controllers: V2ControllerRows(p, state); break;
				case V2Tab::Console: V2ConsoleRows(p); break;
				case V2Tab::System: V2SystemRows(p); break;
				default: V2PatchRows(p); break;
			}
			break;
		}
		case Page::Pad:
			p.tabs = true;
			V2PadRows(p, state);
			break;
		case Page::PadMapping:
			p.tabs = true;
			V2MappingRows(p, state);
			break;
		case Page::PadPick:
			V2PickRows(p, state);
			break;
		case Page::ConfirmExit:
		case Page::ConfirmRestart: {
			const bool restart = state.page == Page::ConfirmRestart;
			p.title            = restart ? "Restart the game?" : "Exit the game?";
			p.header.emplace_back("Progress the game has not saved is lost.");
			if (restart) {
				if (const int n = NextStartChanges(); n > 0) {
					p.header.push_back("The restart applies " + std::to_string(n) + (n == 1 ? " change." : " changes."));
				}
			}
			p.prompts   = {{V2Icon::Cross, restart ? "Restart game" : "Exit game"}, {V2Icon::Circle, "Cancel"}};
			p.on_accept = [restart] {
				SetState({});
				if (restart) {
					MarkUserRestart();
				} else {
					MarkUserExit();
				}
				LeaveGame();
			};
			break;
		}
		case Page::Trophies: V2TrophyRows(p); break;
		case Page::HdrAdjust: V2HdrRows(p); break;
		case Page::DeckyAsk: {
			namespace DB     = DeckyBundle;
			const DB::Status s = DB::Get();
			const bool restore = state.what == 1;
			p.card             = true;
			if (restore) {
				p.title = "Restore the previous Decky plugin?";
				p.header.push_back("Installed: " + s.installed + "  \xc2\xb7  restores: " + s.backup);
			} else {
				p.title = s.state == DB::State::NotInstalled ? "Install the Decky plugin?"
				          : s.state == DB::State::Older      ? "Update the Decky plugin?"
				                                             : "Replace the Decky plugin?";
				p.header.push_back("Installed: " + (s.state == DB::State::NotInstalled ? std::string("none") : s.installed) +
				                   "  \xc2\xb7  shipped with Kyty: " + s.shipped);
			}
			p.header.emplace_back("Decky Loader installs it. A copy of the installed plugin is kept for Restore.");
			p.header.emplace_back("After the game: before Steam starts again. Now: the game keeps running.");
			const char* what = restore ? "restore" : "install";
			static constexpr const char* kLabels[] = {"After the game", "Now", "Cancel"};
			for (int i = 0; i < 3; i++) {
				V2Row r;
				r.label    = kLabels[i];
				r.activate = [i, what] {
					if (i == 0) DeckyBundle::RequestAfterGame(what);
					if (i == 1) DeckyBundle::StartNow(what);
					SetState(V2SettingsState(static_cast<int>(V2Tab::System)));
				};
				p.rows.push_back(std::move(r));
			}
			break;
		}
		case Page::MakoAsk: {
			namespace MM      = MakoModel;
			std::string dir   = MM::Dir();
			const char* home  = std::getenv("HOME");
			if (home != nullptr && home[0] == '/' && dir.rfind(home, 0) == 0) dir = "~" + dir.substr(std::strlen(home));
			p.title = "Download MAKO FG's model?";
			p.header.push_back(std::string("MAKO FG ") + MM::kVersion + " by Eugenio Segala: the two model files Kyty's MAKO frame generation reads, and their licence (" +
			                   std::to_string(MM::kBytes / 1024) + " KB).");
			p.header.push_back(std::string("From ") + MM::kSource + " at a fixed commit; each file is checked (SHA-256) before it is used.");
			p.header.emplace_back("Not part of KytyPS5-Native. Licence: Creative Commons Attribution-NonCommercial 4.0 (creativecommons.org/licenses/by-nc/4.0): non-commercial use only, with credit to the author.");
			p.header.push_back("Saved in " + dir + ". The Decky plugin's Setup tab can remove it.");
			p.prompts   = {{V2Icon::Cross, "Accept and download"}, {V2Icon::Circle, "Cancel"}};
			p.on_accept = [] {
				MakoModel::Start();
				SetState(V2SettingsState(static_cast<int>(V2Tab::Graphics)));
			};
			break;
		}
		case Page::MakoProgramAsk: {
			namespace MM      = MakoModel;
			std::string dir   = MM::ProgramFolder();
			const char* home  = std::getenv("HOME");
			if (home != nullptr && home[0] == '/' && dir.rfind(home, 0) == 0) dir = "~" + dir.substr(std::strlen(home));
			p.title = "Download MAKO FG's program?";
			p.header.push_back(std::string("MAKO FG ") + MM::kProgramVersion + " by Eugenio Segala: its own program (mako-fg-host), the model files it reads, its licence and third-party notices (" +
			                   std::to_string(MM::kProgramBytes / (1024 * 1024)) + " MB).");
			p.header.push_back(std::string("From ") + MM::kSource + " at a fixed commit; each file is checked (SHA-256) before it is used.");
			p.header.emplace_back("Not part of KytyPS5-Native. The program is published in binary form only; its terms allow using it unmodified, free of charge and for non-commercial purposes only, to run MAKO FG models.");
			p.header.emplace_back("The model: Creative Commons Attribution-NonCommercial 4.0 (creativecommons.org/licenses/by-nc/4.0): non-commercial use only, with credit to the author. The full terms are the LICENSE file saved with it.");
			p.header.push_back("Kyty starts it as a separate program when MAKO FG variant is Original MAKO FG program. Saved in " + dir + ". The Decky plugin's Setup tab can remove it.");
			p.prompts   = {{V2Icon::Cross, "Accept and download"}, {V2Icon::Circle, "Cancel"}};
			p.on_accept = [] {
				MakoModel::Start(MakoModel::What::Program);
				SetState(V2SettingsState(static_cast<int>(V2Tab::Graphics)));
			};
			break;
		}
		case Page::FallbackAsk: {
			const IP::Fallback& f = g_fb_shown.f;
			p.title = std::string(IP::RowLabel(IP::FallbackRow(f.row))) + " changed";
			p.header.push_back(IP::FallbackText(f));
			for (const auto& l: g_fb_shown.lines) p.header.push_back(l);
			p.prompts   = {{V2Icon::Cross, "OK"}};
			p.on_accept = [] {
				if (SDL_GetTicksNS() - g_unasked_since < kUnaskedGuardNs) {
					return; // (a press meant for the game)
				}
				SetState(g_fb_back);
			};
			break;
		}
		case Page::PadJoin: {
			const PadRows rows = ReadPadRows();
			const auto*   pad  = FindPad(rows, state.pad);
			const int     next = Libs::Controller::NextPlayer();
			p.card             = true;
			p.title            = "Who plays with this controller?";
			if (pad != nullptr) p.header.emplace_back(pad->name);
			const auto button = [&p](std::string label, std::function<void()> press) {
				V2Row r;
				r.label    = std::move(label);
				r.activate = std::move(press);
				p.rows.push_back(std::move(r));
			};
			const int id = state.pad;
			if (Libs::Controller::KeyboardPlayerSetting() != 1) { // (the keyboard's own otherwise)
				button("Player 1", [id] {
					(void)Libs::Controller::PadJoin(id, 0);
					SetState(g_join_back);
				});
			}
			if (next > 0) { // one whose controller is off goes on; else a new one
				button("Player " + std::to_string(next + 1), [id, next] {
					(void)Libs::Controller::PadJoin(id, next);
					SetState(g_join_back);
				});
			}
			button("Cancel", [] { SetState(g_join_back); });
			break;
		}
		case Page::AskRestart: {
			const int n = NextStartChanges();
			p.title     = "Restart now to apply?";
			p.header.push_back(std::to_string(n) + (n == 1 ? " change takes" : " changes take") + " effect when the game restarts.");
			p.header.emplace_back("Progress the game has not saved is lost.");
			p.prompts   = {{V2Icon::Cross, "Restart game"}, {V2Icon::Circle, "Later"}};
			p.on_accept = [] {
				SetState({});
				MarkUserRestart();
				LeaveGame();
			};
			break;
		}
		case Page::ConfirmKeep: {
			uint64_t deadline = 0;
			{
				std::scoped_lock lock(g_stage_mutex);
				deadline = g_keep.deadline_ns;
			}
			const uint64_t now = SDL_GetTicksNS();
			p.title            = "Keep these settings?";
			p.header.push_back("Reverting in " + std::to_string(deadline > now ? (deadline - now + 999999999ull) / 1000000000ull : 0) + " s");
			p.prompts   = {{V2Icon::Cross, "Keep"}, {V2Icon::Circle, "Revert"}};
			p.on_accept = [] { KeepResolve(true); };
			break;
		}
		case Page::ConfirmLeave: {
			const int n = StagedNow().Count();
			p.card      = true;
			p.title     = "Apply the changes on this page?";
			p.header.push_back(std::to_string(n) + (n == 1 ? " change is" : " changes are") + " not applied yet.");
			static constexpr const char* kLabels[] = {"Apply", "Discard", "Cancel"};
			for (int i = 0; i < static_cast<int>(LeaveItemCount); i++) {
				V2Row r;
				r.label    = kLabels[i];
				r.activate = [i] { AnswerLeave(i); };
				p.rows.push_back(std::move(r));
			}
			break;
		}
		default: break;
	}
	if (p.tabs) { // a next-start row says what its mark means
		for (auto& r: p.rows) {
			if (r.next) r.desc = "\xe2\x86\xbb Takes effect when the game restarts. " + r.desc;
		}
	}
	return p;
}

void V2Back(const MenuState& state) {
	switch (state.page) {
		case Page::Main: CloseMenu(); break;
		case Page::Settings: {
			const MenuState to = V2MainState(V2Main::Settings);
			if (!LeavePrompt(state, to) && !V2AskRestart(to)) SetState(to);
			break;
		}
		case Page::AskRestart: SetState(g_ask_then); break; // Later
		case Page::Trophies: SetState(V2MainState(V2Main::Trophies)); break;
		case Page::HdrAdjust: SetState(V2SettingsState(static_cast<int>(V2Tab::Console))); break;
		case Page::Pad: {
			const PadRows rows = ReadPadRows();
			MenuState     s    = V2SettingsState(state.tab);
			if (state.pad == Libs::Controller::HEADSET_PAD_ID && Vr::OpenXrConnected()) s.selected = rows.n; // (behind the pads)
			for (int i = 0; i < rows.n; i++) {
				if (rows.pads[static_cast<size_t>(i)].id == state.pad) s.selected = i;
			}
			SetState(s);
			break;
		}
		case Page::PadMapping: {
			const auto rows = PadPageRows(state.pad);
			const auto it   = std::find(rows.begin(), rows.end(), PadRow::Mapping);
			MenuState  s    = state;
			s.page          = Page::Pad;
			s.selected      = it != rows.end() ? static_cast<int>(it - rows.begin()) : 0;
			SetState(s);
			break;
		}
		case Page::PadPick: SetState({Page::PadMapping, state.ret, state.pad, state.all_games, state.tab}); break;
		case Page::DeckyAsk: SetState(V2SettingsState(static_cast<int>(V2Tab::System))); break;
		case Page::MakoAsk: // (closed without accepting: the choice it was offered for is dropped)
			g_after_model.clear();
			g_declined_model = true;
			SetState(V2SettingsState(static_cast<int>(V2Tab::Graphics)));
			break;
		case Page::MakoProgramAsk:
			g_after_program    = false;
			g_declined_program = true;
			SetState(V2SettingsState(static_cast<int>(V2Tab::Graphics)));
			break;
		case Page::FallbackAsk: SetState(g_fb_back); break;
		case Page::PadJoin: SetState(g_join_back); break;
		case Page::ConfirmExit: SetState(V2MainState(V2Main::Exit)); break;
		case Page::ConfirmRestart: SetState(V2MainState(V2Main::Restart)); break;
		case Page::ConfirmKeep: KeepResolve(false); break;
		case Page::ConfirmLeave: SetState(g_leave_back); break;
		default: SetState({}); break;
	}
}

// L1 / R1 (Q / E): the previous / next tab, from anywhere under Settings. Leaving a tab with staged rows asks first.
void V2TabStep(int step) {
	const MenuState state = GetState();
	if (state.page != Page::Settings && state.page != Page::Pad && state.page != Page::PadMapping) return;
	const auto tabs = V2Tabs();
	const auto cur  = std::find(tabs.begin(), tabs.end(), V2TabOf(state));
	const int  at   = static_cast<int>(cur - tabs.begin());
	const int  n    = static_cast<int>(tabs.size());
	const int  to   = static_cast<int>(tabs[static_cast<size_t>((at + step + n) % n)]);
	g_v2_tab        = to;
	const MenuState next = V2SettingsState(to);
	if (!LeavePrompt(state, next)) SetState(next);
}

// Navigation shared by the gamepad and the keyboard. True when the menu took the input. `repeat`: a held direction's
// repeat (timer, or a keyboard repeat), which does not wrap around.
bool V2Navigate(int up_down, int left_right, bool accept, bool back, bool repeat = false) {
	MenuState state = GetState();
	if (state.page == Page::Closed) return false;
	V2Page    p = V2Build(state);
	const int n = static_cast<int>(p.rows.size());
	if (back) {
		V2Back(state);
		return true;
	}
	if (p.on_accept) { // a dialog answered with buttons: only Cross and Circle
		if (accept) p.on_accept();
		g_revision.fetch_add(1, std::memory_order_acq_rel);
		return true;
	}
	if (n == 0) return true;
	const int sel = V2FocusRow(p, state.selected);
	if (p.grid > 0) { // the picker: arrows move in the grid (a new press wraps in its row / column, a held one stops)
		const int cols = p.grid, rows = (n + cols - 1) / cols, row = sel / cols, col = sel % cols;
		int       to   = sel;
		if (left_right != 0) {
			const int in_row = std::min(cols, n - row * cols);
			const int c      = col + left_right;
			if (!repeat || (c >= 0 && c < in_row)) to = row * cols + (c + in_row) % in_row;
		} else if (up_down != 0) {
			const int r = row + up_down;
			if (!repeat || (r >= 0 && r < rows && r * cols + col < n)) {
				int rr = (r + rows) % rows;
				if (rr * cols + col >= n) rr = up_down > 0 ? 0 : rr - 1; // a short last row
				to = rr * cols + col;
			}
		} else if (accept && p.rows[static_cast<size_t>(sel)].activate) {
			p.rows[static_cast<size_t>(sel)].activate();
			g_revision.fetch_add(1, std::memory_order_acq_rel);
			return true;
		}
		if (to != sel) {
			state.selected = to;
			SetState(state);
		}
		return true;
	}
	if (p.card) { // buttons in a row: Left / Right move the focus (no wrap), Cross presses, Up / Down do nothing
		if (left_right != 0 && sel + left_right >= 0 && sel + left_right < n) {
			state.selected = sel + left_right;
			SetState(state);
		} else if (accept && p.rows[static_cast<size_t>(sel)].activate) {
			p.rows[static_cast<size_t>(sel)].activate();
			g_revision.fetch_add(1, std::memory_order_acq_rel);
		}
		return true;
	}
	if (up_down != 0) {
		int to = sel;
		for (int i = 0; i < n; i++) { // (past group headings: not focusable)
			if (repeat && (to + up_down < 0 || to + up_down >= n)) return true; // a held direction stops at the ends
			to = (to + up_down + n) % n;
			if (!p.rows[static_cast<size_t>(to)].heading) break;
		}
		state.selected = to;
		if (state.page == Page::Settings) {
			g_v2_tab                 = static_cast<int>(V2TabOf(state));
			g_v2_row[g_v2_tab]       = state.selected;
		}
		SetState(state);
		return true;
	}
	V2Row& r = p.rows[static_cast<size_t>(sel)];
	if (left_right != 0) {
		if (r.enabled && r.step && (left_right < 0 ? r.can_left : r.can_right)) r.step(left_right);
		g_revision.fetch_add(1, std::memory_order_acq_rel);
	} else if (accept) {
		if (r.enabled && r.activate) r.activate();
		g_revision.fetch_add(1, std::memory_order_acq_rel);
	}
	return true;
}

bool V2LeftRightRepeats(const MenuState& state) {
	const V2Page p = V2Build(state);
	return state.selected >= 0 && state.selected < static_cast<int>(p.rows.size()) && p.rows[static_cast<size_t>(state.selected)].repeat;
}

// Triangle (R on the keyboard) held 0.5 s: the focused row back to its default. A one-shot timer posts kResetTick; a
// release before it bumps the token, so the tick does nothing.
constexpr int         kResetTick    = -2;
std::atomic<uint32_t> g_reset_token {0};
SDL_TimerID           g_reset_timer = 0; // window thread
constexpr uint64_t    kResetHoldNs  = 500000000ull;
std::atomic<uint64_t> g_reset_since {0}; // SDL_GetTicksNS at the press while the hold runs, else 0 (the ring around Triangle)

Uint32 ResetTick(void* userdata, SDL_TimerID /*timer*/, Uint32 /*interval*/) {
	SDL_Event e {};
	e.type       = g_repeat_event;
	e.user.code  = kResetTick;
	e.user.data1 = userdata; // the token at the press
	SDL_PushEvent(&e);
	return 0;
}
void V2ResetArm() {
	if (g_repeat_event == 0) g_repeat_event = SDL_RegisterEvents(1);
	if (g_repeat_event == 0) return;
	if (g_reset_timer != 0) SDL_RemoveTimer(g_reset_timer);
	const uint32_t token = g_reset_token.fetch_add(1) + 1;
	g_reset_timer        = SDL_AddTimer(static_cast<Uint32>(kResetHoldNs / 1000000ull), ResetTick,
	                                    reinterpret_cast<void*>(static_cast<uintptr_t>(token)));
	g_reset_since.store(SDL_GetTicksNS(), std::memory_order_release);
}
void V2ResetCancel() {
	g_reset_token.fetch_add(1);
	g_reset_since.store(0, std::memory_order_release);
	if (g_reset_timer != 0) {
		SDL_RemoveTimer(g_reset_timer);
		g_reset_timer = 0;
	}
}
void V2ResetFire(const SDL_Event& event) {
	g_reset_timer = 0;
	g_reset_since.store(0, std::memory_order_release);
	if (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(event.user.data1)) != g_reset_token.load() || !GameMenuOpen()) return;
	const MenuState state = GetState();
	V2Page          p     = V2Build(state);
	if (state.selected >= 0 && state.selected < static_cast<int>(p.rows.size())) {
		V2Row& r = p.rows[static_cast<size_t>(state.selected)];
		if (r.enabled && r.reset) {
			r.reset();
			std::fprintf(stderr, "game menu: reset %s\n", r.label.c_str());
		}
	}
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

// ---- drawing: a panel on the left third inside the 90 % safe area; tab bar, list, status, description, buttons ----
ImVec2 V2TextSize(ImFont* font, float size, const char* text, float wrap = 0.0f) {
	return font->CalcTextSizeA(size, FLT_MAX, wrap, text);
}

// The text as it fits in `room`: whole, or cut at a character (UTF-8) and ended with an ellipsis.
std::string V2Fit(ImFont* font, float size, const std::string& text, float room) {
	if (V2TextSize(font, size, text.c_str()).x <= room) return text;
	std::string t = text;
	while (!t.empty()) {
		t.pop_back();
		while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0u) == 0x80u) t.pop_back();
		while (!t.empty() && t.back() == ' ') t.pop_back();
		if (V2TextSize(font, size, (t + "\xe2\x80\xa6").c_str()).x <= room) return t + "\xe2\x80\xa6";
	}
	return {};
}

// The same in the menu's own running text, which names Cross and shows the square.
void V2NameButtons(std::string* text) {
	const std::pair<std::string, const char*> names[] = {
	    {"Cross: ", V2IconLetter(V2Icon::Cross)}, {"Cross on ", V2IconLetter(V2Icon::Cross)}, {std::string(kIconSquare) + " applies", V2IconLetter(V2Icon::Square)}};
	for (const auto& [name, letter]: names) {
		if (letter == nullptr) return;
		const size_t length = name.find(' '); // the button; what follows it stays
		const bool   colon  = name[length - 1] == ':';
		for (size_t at = 0; (at = text->find(name, at)) != std::string::npos; at++) {
			text->replace(at, length - (colon ? 1 : 0), letter);
		}
	}
}
V2Page V2Named(V2Page p) {
	for (auto& r: p.rows) V2NameButtons(&r.desc);
	for (auto* lines: {&p.header, &p.status, &p.warn}) {
		for (auto& l: *lines) V2NameButtons(&l);
	}
	return p;
}

// One button icon on a text line of height `size` whose top is at `at`; returns its width.
float V2DrawIcon(ImDrawList* draw, ImFont* font, V2Icon icon, ImVec2 at, float size, ImU32 col) {
	const float  t = std::max(size * 0.085f, 1.5f); // stroke
	const float  r = size * 0.34f;                  // the symbol's half size
	if (icon == V2Icon::L1 || icon == V2Icon::R1) {
		const char*  text = icon == V2Icon::L1 ? "L1" : "R1";
		const float  fs   = size * 0.55f;
		const ImVec2 tsz  = V2TextSize(font, fs, text);
		const float  w    = tsz.x + size * 0.5f, h = size * 0.78f;
		const ImVec2 a(at.x + t * 0.5f, at.y + (size - h) * 0.5f);
		draw->AddRect(a, {a.x + w, a.y + h}, col, h * 0.3f, 0, t);
		draw->AddText(font, fs, {a.x + (w - tsz.x) * 0.5f, a.y + (h - tsz.y) * 0.5f}, col, text);
		return w + t;
	}
	const ImVec2 c(at.x + r + t, at.y + size * 0.52f);
	if (const char* letter = V2IconLetter(icon); letter != nullptr) { // (as wide as the symbols)
		const float  fs  = size * 0.55f;
		const ImVec2 tsz = V2TextSize(font, fs, letter);
		draw->AddCircle(c, r + t * 0.5f, col, 0, t);
		draw->AddText(font, fs, {c.x - tsz.x * 0.5f, c.y - tsz.y * 0.5f}, col, letter);
		return 2.0f * (r + t);
	}
	switch (icon) {
		case V2Icon::Circle: draw->AddCircle(c, r, col, 0, t); break;
		case V2Icon::Square: draw->AddRect({c.x - r * 0.86f, c.y - r * 0.86f}, {c.x + r * 0.86f, c.y + r * 0.86f}, col, 0.0f, 0, t); break;
		case V2Icon::Triangle:
			draw->AddTriangle({c.x, c.y - r * 0.95f}, {c.x + r, c.y + r * 0.75f}, {c.x - r, c.y + r * 0.75f}, col, t);
			break;
		default: // Cross
			draw->AddLine({c.x - r * 0.85f, c.y - r * 0.85f}, {c.x + r * 0.85f, c.y + r * 0.85f}, col, t);
			draw->AddLine({c.x - r * 0.85f, c.y + r * 0.85f}, {c.x + r * 0.85f, c.y - r * 0.85f}, col, t);
			break;
	}
	return 2.0f * (r + t);
}

// Trophy icons for the Trophies page, decoded on the render thread for the rows on screen only, shrunk to the size they
// are drawn at (96 px at 4K: 36 KiB, plus the same on the GPU), at most kTrophyIconsMax kept (least recently drawn
// evicted) and all dropped when the page is left or the menu closes. Two decodes a frame at most.
struct V2IconSlot {
	int                            id   = 0;
	std::unique_ptr<ImTextureData> tex;  // null: the icon could not be decoded (not tried again while the page is open)
	uint64_t                       used = 0;
};
constexpr size_t                            kTrophyIconsMax = 16;
std::vector<V2IconSlot>                     g_icon_slots;
std::vector<std::unique_ptr<ImTextureData>> g_icon_retired; // until the backend has destroyed them
uint64_t                                    g_icon_tick    = 0;
int                                         g_icon_decoded = 0, g_icon_px = 0;
size_t                                      g_icon_peak    = 0;
std::atomic<bool>                           g_icon_pending {false}; // icons held or retired: keep overlay frames coming

void V2IconRetire(std::unique_ptr<ImTextureData> tex) {
	if (tex == nullptr) return;
	tex->WantDestroyNextFrame = true; // (the backend may still have it in a frame in flight)
	g_icon_retired.push_back(std::move(tex));
}

// Every drawn menu frame (closed included, when one is drawn): forget destroyed textures; leave the page: drop all.
void V2IconHousekeep(const MenuState& state) {
	std::erase_if(g_icon_retired, [](const auto& tex) {
		if (tex->Status != ImTextureStatus_Destroyed) return false;
		ImGui::UnregisterUserTexture(tex.get());
		return true;
	});
	g_icon_pending.store(!g_icon_slots.empty() || !g_icon_retired.empty(), std::memory_order_release);
	if (state.page == Page::Trophies || g_icon_slots.empty()) return;
	g_icon_pending.store(true, std::memory_order_release);
	for (auto& slot: g_icon_slots) V2IconRetire(std::move(slot.tex));
	g_icon_slots.clear();
	std::fprintf(stderr, "game menu: trophy icons: %d decoded, at most %zu held, %d px (%d KiB each, as much again on the GPU)\n",
	             g_icon_decoded, g_icon_peak, g_icon_px, g_icon_px * g_icon_px * 4 / 1024);
	g_icon_decoded = 0;
	g_icon_peak    = 0;
}

std::unique_ptr<ImTextureData> V2DecodeIcon(const std::vector<std::byte>& png, int px) {
	if (png.empty() || png.size() > (16u << 20) || px <= 0) return nullptr;
	const auto* data = reinterpret_cast<const stbi_uc*>(png.data());
	const int   size = static_cast<int>(png.size());
	int         w = 0, h = 0;
	if (!stbi_info_from_memory(data, size, &w, &h, nullptr) || w <= 0 || h <= 0 || w > 1024 || h > 1024) return nullptr;
	stbi_uc* src = stbi_load_from_memory(data, size, &w, &h, nullptr, 4);
	if (src == nullptr) return nullptr;
	auto tex = std::make_unique<ImTextureData>();
	tex->Create(ImTextureFormat_RGBA32, px, px);
	auto* dst = static_cast<unsigned char*>(tex->Pixels);
	for (int oy = 0; oy < px; oy++) { // area average (the icon only shrinks; a smaller one is stretched)
		const int y0 = oy * h / px, y1 = std::max(y0 + 1, (oy + 1) * h / px);
		for (int ox = 0; ox < px; ox++) {
			const int x0 = ox * w / px, x1 = std::max(x0 + 1, (ox + 1) * w / px);
			uint32_t  acc[4] {};
			for (int y = y0; y < y1; y++) {
				const stbi_uc* row = src + (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x0)) * 4u;
				for (int x = x0; x < x1; x++, row += 4) {
					for (int c = 0; c < 4; c++) acc[c] += row[c];
				}
			}
			const uint32_t n   = static_cast<uint32_t>((y1 - y0) * (x1 - x0));
			unsigned char* out = dst + (static_cast<size_t>(oy) * static_cast<size_t>(px) + static_cast<size_t>(ox)) * 4u;
			for (int c = 0; c < 4; c++) out[c] = static_cast<unsigned char>(acc[c] / n);
		}
	}
	stbi_image_free(src);
	tex->UseColors = true;
	ImGui::RegisterUserTexture(tex.get());
	return tex;
}

ImTextureData* V2TrophyIcon(int id, int px, int& budget) {
	for (auto& slot: g_icon_slots) {
		if (slot.id == id) {
			slot.used = ++g_icon_tick;
			return slot.tex.get();
		}
	}
	if (budget <= 0) return nullptr;
	budget--;
	std::vector<std::byte> png;
	V2IconSlot             slot;
	slot.id   = id;
	slot.used = ++g_icon_tick;
	if (LibNpTrophy2::GetTrophyIconPng(id, &png)) slot.tex = V2DecodeIcon(png, px);
	if (slot.tex) {
		g_icon_decoded++;
		g_icon_px = px;
	}
	if (g_icon_slots.size() >= kTrophyIconsMax) {
		const auto old = std::min_element(g_icon_slots.begin(), g_icon_slots.end(), [](const auto& a, const auto& b) { return a.used < b.used; });
		V2IconRetire(std::move(old->tex));
		g_icon_slots.erase(old);
	}
	g_icon_slots.push_back(std::move(slot));
	g_icon_peak = std::max(g_icon_peak, g_icon_slots.size());
	return g_icon_slots.back().tex.get();
}

// A soft drop shadow under a rounded panel: rounded rectangles growing outward and fading, moved down a little. Drawn on
// the background draw list before the panel (the panel's own window clips anything outside it). No texture: 8 shapes.
void V2PanelShadow(ImDrawList* draw, ImVec2 a, ImVec2 b, float rounding, float s) {
	constexpr int kSteps = 8;
	const float   spread = 36.0f * s, drop = 14.0f * s;
	for (int i = kSteps; i >= 1; i--) {
		const float t = static_cast<float>(i) / kSteps, g = spread * t;
		const int   alpha = static_cast<int>(16.0f * (1.0f - t) + 4.0f);
		draw->AddRectFilled({a.x - g, a.y - g + drop}, {b.x + g, b.y + g + drop}, IM_COL32(0, 0, 0, alpha), rounding + g);
	}
}

// A card in the middle of the screen over a dim: the question, its lines, and the answers side by side as button shapes at the right.
// The answers carry their own button icons (`icon`; the first, Cross, on the left), or one of them has the focus and the controls' hint
// is at the left. The menu's dialogs and the game's message boxes (DrawMessageCard).
struct V2Card {
	struct Button {
		std::string           label;
		std::optional<V2Icon> icon;
	};
	std::string              title; // "" none
	std::vector<std::string> lines;
	bool                     bright = false; // the lines are the message itself, not a remark under a title
	std::vector<Button>      buttons;
	int                      focus = -1;
	std::vector<V2Prompt>    hints;
	float                    bar    = -1.0f; // 0..1: a progress bar under the lines
	float                    scroll = 0.0f;  // lines too long for the screen: how far down, in pixels
};
struct V2CardResult {
	int   hovered    = -1;   // the button under the mouse
	float max_scroll = 0.0f; // 0: the lines fit
};
V2CardResult V2DrawCard(ImFont* font, ImVec2 display, const V2Card& card) {
	V2CardResult result;
	const float  s      = std::max(display.y / 2160.0f, 0.3f); // sizes for 4K, as in DrawGameMenuV2
	const float  f_body = 56.0f * s, f_head = 72.0f * s, f_desc = 48.0f * s, f_small = 40.0f * s;
	const ImU32  c_text = IM_COL32(236, 238, 244, 255), c_grey = IM_COL32(160, 166, 180, 255), c_accent = IM_COL32(120, 170, 255, 255);
	auto*        bg     = ImGui::GetBackgroundDrawList();
	const float  cw     = std::min(1500.0f * s, display.x * 0.9f);
	const float  cpad   = 64.0f * s;
	const float  tw     = cw - 2.0f * cpad;
	const float  bh     = f_body * 1.9f; // button height
	const size_t nb     = card.buttons.size();
	float        lines  = 0.0f;
	for (const auto& l: card.lines) lines += V2TextSize(font, f_desc, l.c_str(), tw).y + 10.0f * s;
	const float rest = cpad + (card.title.empty() ? 0.0f : f_head + 24.0f * s) + (card.bar >= 0.0f ? 64.0f * s : 0.0f) +
	                   (nb > 0 ? 40.0f * s + bh : 0.0f) + cpad;
	const float room  = std::max(display.y * 0.9f - rest, f_desc);
	const float shown = std::min(lines, room);
	result.max_scroll = lines - shown;
	const float  scroll = std::clamp(card.scroll, 0.0f, result.max_scroll);
	const float  ch     = rest + shown;
	const ImVec2 c0((display.x - cw) * 0.5f, (display.y - ch) * 0.5f);
	DimBehind(bg, display, 150);
	V2PanelShadow(bg, c0, {c0.x + cw, c0.y + ch}, 28.0f * s, s);
	bg->AddRectFilled(c0, {c0.x + cw, c0.y + ch}, IM_COL32(22, 25, 33, 248), 28.0f * s);
	bg->AddRect(c0, {c0.x + cw, c0.y + ch}, IM_COL32(255, 255, 255, 28), 28.0f * s, 0, 2.0f * s);
	float cy = c0.y + cpad;
	if (!card.title.empty()) {
		bg->AddText(font, f_head, {c0.x + cpad, cy}, c_text, card.title.c_str());
		cy += f_head + 24.0f * s;
	}
	if (result.max_scroll > 0.0f) bg->PushClipRect({c0.x, cy}, {c0.x + cw, cy + shown}, true);
	float ly = cy - scroll;
	for (const auto& l: card.lines) {
		bg->AddText(font, f_desc, {c0.x + cpad, ly}, card.bright ? c_text : c_grey, l.c_str(), nullptr, tw);
		ly += V2TextSize(font, f_desc, l.c_str(), tw).y + 10.0f * s;
	}
	if (result.max_scroll > 0.0f) {
		bg->PopClipRect();
		const float bar = shown * shown / lines, at = cy + (shown - bar) * scroll / result.max_scroll;
		bg->AddRectFilled({c0.x + cw - cpad * 0.5f, at}, {c0.x + cw - cpad * 0.5f + 6.0f * s, at + bar}, c_grey, 3.0f * s);
	}
	cy += shown;
	if (card.bar >= 0.0f) {
		cy += 40.0f * s;
		const float full = c0.x + cpad + tw, part = c0.x + cpad + tw * std::min(card.bar, 1.0f);
		bg->AddRectFilled({c0.x + cpad, cy}, {full, cy + 24.0f * s}, IM_COL32(255, 255, 255, 30), 12.0f * s);
		if (card.bar > 0.0f) bg->AddRectFilled({c0.x + cpad, cy}, {std::max(part, c0.x + cpad + 24.0f * s), cy + 24.0f * s}, c_accent, 12.0f * s);
		cy += 24.0f * s;
	}
	if (nb == 0) return result;
	cy += 40.0f * s;
	const float              bpad = 40.0f * s, bgap = 32.0f * s, isz = f_body;
	std::vector<float>       widths;
	std::vector<std::string> labels;
	float                    total = bgap * static_cast<float>(nb - 1);
	for (const auto& b: card.buttons) {
		const float iw = !b.icon ? 0.0f : (*b.icon == V2Icon::L1 || *b.icon == V2Icon::R1 ? isz * 1.5f : isz * 0.85f) + isz * 0.35f;
		const float whole = 2.0f * bpad + iw + V2TextSize(font, f_body, b.label.c_str()).x;
		labels.push_back(b.label);
		widths.push_back(whole);
		total += whole;
	}
	if (total > tw) { // the widest are cut, to one width that uses the room the others leave
		float               left_room = tw - bgap * static_cast<float>(nb - 1), most = 0.0f;
		std::vector<float>  sorted    = widths;
		std::sort(sorted.begin(), sorted.end());
		for (size_t i = 0; i < nb; i++) {
			most = left_room / static_cast<float>(nb - i);
			if (sorted[i] > most) break;
			left_room -= sorted[i];
		}
		total = bgap * static_cast<float>(nb - 1);
		for (size_t i = 0; i < nb; i++) {
			if (widths[i] > most) {
				labels[i] = V2Fit(font, f_body, labels[i], most - 2.0f * bpad);
				widths[i] = most;
			}
			total += widths[i];
		}
	}
	const ImVec2 mouse = ImGui::GetIO().MousePos;
	const float  left  = c0.x + cw - cpad - total;
	float        bx    = left;
	for (size_t i = 0; i < nb; i++) {
		const auto& b     = card.buttons[i];
		const bool  focus = static_cast<int>(i) == card.focus;
		bg->AddRectFilled({bx, cy}, {bx + widths[i], cy + bh}, IM_COL32(255, 255, 255, focus ? 64 : (b.icon && i == 0) ? 30 : 16), bh * 0.5f);
		if (focus) bg->AddRect({bx, cy}, {bx + widths[i], cy + bh}, c_text, bh * 0.5f, 0, 3.0f * s);
		float tx = bx + bpad;
		if (b.icon) tx += V2DrawIcon(bg, font, *b.icon, {tx, cy + (bh - isz) * 0.5f}, isz, c_text) + isz * 0.35f;
		bg->AddText(font, f_body, {tx, cy + (bh - f_body) * 0.5f}, focus || b.icon ? c_text : c_grey, labels[i].c_str());
		if (mouse.x >= bx && mouse.x < bx + widths[i] && mouse.y >= cy && mouse.y < cy + bh) result.hovered = static_cast<int>(i);
		bx += widths[i] + bgap;
	}
	float need = 0.0f;
	for (const V2Prompt& h: card.hints) need += f_small * 1.3f + V2TextSize(font, f_small, h.label.c_str()).x + 32.0f * s;
	if (c0.x + cpad + need <= left) { // the hint, small, at the left of the buttons
		float       hx = c0.x + cpad;
		const float hy = cy + (bh - f_small) * 0.5f;
		for (const V2Prompt& h: card.hints) {
			hx += V2DrawIcon(bg, font, h.icon, {hx, hy}, f_small, c_grey) + f_small * 0.3f;
			bg->AddText(font, f_small, {hx, hy}, c_grey, h.label.c_str());
			hx += V2TextSize(font, f_small, h.label.c_str()).x + 32.0f * s;
		}
	}
	return result;
}

void DrawGameMenuV2(vk::Extent2D extent, const MenuState& state) {
	const ImVec2 display(static_cast<float>(extent.width), static_cast<float>(extent.height));
	const float  s      = std::max(display.y / 2160.0f, 0.3f); // sizes below are for 4K
	ImFont*      font   = g_menu_font != nullptr ? g_menu_font : ImGui::GetFont();
	// menu-design.md section 5: body 56 px, headers 72 px, description 48 px at 4K; panel 40 % wide (at least 1536 px
	// at 4K; one third cut most labels and values short) inside the central 90 %.
	const float  f_body = 56.0f * s, f_head = 72.0f * s, f_desc = 48.0f * s, f_small = 40.0f * s;
	const float  x0 = display.x * 0.05f, y0 = display.y * 0.05f;
	const float  w = std::min(std::max(display.x * 0.40f, 1536.0f * s), display.x * 0.90f), h = display.y * 0.90f;
	const float  pad = 52.0f * s;
	const ImU32  c_text = IM_COL32(236, 238, 244, 255), c_grey = IM_COL32(160, 166, 180, 255), c_dim = IM_COL32(110, 114, 126, 255);
	const ImU32  c_value = IM_COL32(170, 205, 255, 255), c_amber = IM_COL32(255, 184, 72, 255), c_accent = IM_COL32(120, 170, 255, 255);

	const V2Page p   = V2Named(V2Build(state));
	const int    n   = static_cast<int>(p.rows.size());
	const int    sel = V2FocusRow(p, state.selected);
	if (state.page == Page::HdrAdjust) V2HdrPattern(display, sel);

	// The button picker: a card over a dim, the title and scope, then the choices as a grid of cells; the focused cell
	// outlined, the current choice in the value colour with a bar under it.
	if (p.grid > 0) {
		auto*       bg    = ImGui::GetBackgroundDrawList();
		const int   cols  = p.grid, rows = (n + cols - 1) / cols;
		const float cw    = std::min(2000.0f * s, display.x * 0.9f);
		const float cpad  = 64.0f * s, gap = 20.0f * s;
		const float cellw = (cw - 2.0f * cpad - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
		const float cellh = f_desc * 2.2f;
		const float ch    = cpad + f_head + 16.0f * s + f_desc + 40.0f * s + static_cast<float>(rows) * (cellh + gap) + 24.0f * s +
		                 f_small + cpad;
		const ImVec2 c0((display.x - cw) * 0.5f, (display.y - ch) * 0.5f);
		DimBehind(bg, display, 150);
		V2PanelShadow(bg, c0, {c0.x + cw, c0.y + ch}, 28.0f * s, s);
		bg->AddRectFilled(c0, {c0.x + cw, c0.y + ch}, IM_COL32(22, 25, 33, 248), 28.0f * s);
		bg->AddRect(c0, {c0.x + cw, c0.y + ch}, IM_COL32(255, 255, 255, 28), 28.0f * s, 0, 2.0f * s);
		float cy = c0.y + cpad;
		bg->AddText(font, f_head, {c0.x + cpad, cy}, c_text, p.title.c_str());
		cy += f_head + 16.0f * s;
		for (const auto& l: p.header) bg->AddText(font, f_desc, {c0.x + cpad, cy}, c_grey, l.c_str());
		cy += f_desc + 40.0f * s;
		for (int i = 0; i < n; i++) {
			const auto& r     = p.rows[static_cast<size_t>(i)];
			const float x     = c0.x + cpad + static_cast<float>(i % cols) * (cellw + gap);
			const float y     = cy + static_cast<float>(i / cols) * (cellh + gap);
			const bool  focus = i == sel;
			bg->AddRectFilled({x, y}, {x + cellw, y + cellh}, IM_COL32(255, 255, 255, focus ? 64 : 16), 14.0f * s);
			if (focus) bg->AddRect({x, y}, {x + cellw, y + cellh}, c_text, 14.0f * s, 0, 3.0f * s);
			const std::string label = V2Fit(font, f_desc, r.label, cellw - 32.0f * s);
			const ImVec2      ts    = V2TextSize(font, f_desc, label.c_str());
			bg->AddText(font, f_desc, {x + (cellw - ts.x) * 0.5f, y + (cellh - ts.y) * 0.5f},
			            r.staged ? c_value : focus ? c_text : c_grey, label.c_str());
			if (r.staged) {
				bg->AddRectFilled({x + cellw * 0.3f, y + cellh - 12.0f * s}, {x + cellw * 0.7f, y + cellh - 6.0f * s}, c_accent, 3.0f * s);
			}
		}
		cy += static_cast<float>(rows) * (cellh + gap) + 24.0f * s;
		float hx = c0.x + cpad;
		for (const V2Prompt& h: {V2Prompt {V2Icon::Cross, "Select"}, V2Prompt {V2Icon::Circle, "Cancel"}}) {
			hx += V2DrawIcon(bg, font, h.icon, {hx, cy}, f_small, c_grey) + f_small * 0.3f;
			bg->AddText(font, f_small, {hx, cy}, c_grey, h.label.c_str());
			hx += V2TextSize(font, f_small, h.label.c_str()).x + 32.0f * s;
		}
		return;
	}

	// A dialog answered with buttons (Exit, Restart, Keep, Restart now).
	if (!p.prompts.empty() || p.card) {
		V2Card card;
		card.title = p.title;
		card.lines = p.header;
		if (p.card) {
			for (const auto& r: p.rows) card.buttons.push_back({r.label, std::nullopt});
			card.focus = sel;
			card.hints = {{V2Icon::Cross, "Select"}, {V2Icon::Circle, "Cancel"}};
		} else {
			for (const auto& pr: p.prompts) card.buttons.push_back({pr.label, pr.icon});
		}
		(void)V2DrawCard(font, display, card);
		return;
	}

	ImGui::SetNextWindowPos({x0, y0}, ImGuiCond_Always);
	ImGui::SetNextWindowSize({w, h}, ImGuiCond_Always);
	constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
	                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBackground;
	ImGui::Begin("##KytyGameMenuV2", nullptr, flags);
	auto* draw = ImGui::GetWindowDrawList();
	V2PanelShadow(ImGui::GetBackgroundDrawList(), {x0, y0}, {x0 + w, y0 + h}, 24.0f * s, s);
	draw->AddRectFilled({x0, y0}, {x0 + w, y0 + h}, IM_COL32(14, 16, 22, 236), 24.0f * s);
	const float left = x0 + pad, right = x0 + w - pad, inner = right - left;
	float       y    = y0 + pad * 0.7f;

	// Tab bar (Settings and its pages): "L1  previous  [current]  next  R1", the current tab underlined.
	if (p.tabs) {
		const auto  tabs = V2Tabs();
		const auto  cur  = V2TabOf(state);
		const int   at   = static_cast<int>(std::find(tabs.begin(), tabs.end(), cur) - tabs.begin());
		const int   tn   = static_cast<int>(tabs.size());
		const char* prev = kV2TabNames[static_cast<int>(tabs[static_cast<size_t>((at + tn - 1) % tn)])];
		const char* next = kV2TabNames[static_cast<int>(tabs[static_cast<size_t>((at + 1) % tn)])];
		const char* name = kV2TabNames[static_cast<int>(cur)];
		(void)V2DrawIcon(draw, font, V2Icon::L1, {left, y}, f_head * 0.8f, c_grey);
		const float r1w = V2TextSize(font, f_head * 0.8f * 0.55f, "R1").x + f_head * 0.8f * 0.6f;
		(void)V2DrawIcon(draw, font, V2Icon::R1, {right - r1w, y}, f_head * 0.8f, c_grey);
		const float nw = V2TextSize(font, f_head, name).x;
		const float cx = left + inner * 0.5f;
		draw->AddText(font, f_head, {cx - nw * 0.5f, y}, c_text, name);
		draw->AddRectFilled({cx - nw * 0.5f, y + f_head * 1.12f}, {cx + nw * 0.5f, y + f_head * 1.12f + 6.0f * s}, c_accent, 3.0f * s);
		if (tn > 1) {
			const float pw = V2TextSize(font, f_desc, prev).x;
			draw->AddText(font, f_desc, {std::max(left + r1w * 1.6f, cx - nw * 0.5f - 48.0f * s - pw), y + (f_head - f_desc) * 0.5f}, c_grey, prev);
			draw->AddText(font, f_desc, {cx + nw * 0.5f + 48.0f * s, y + (f_head - f_desc) * 0.5f}, c_grey, next);
		}
		char dots[16] = {};
		std::snprintf(dots, sizeof(dots), "%d / %d", at + 1, tn);
		y += f_head * 1.12f + 6.0f * s + 18.0f * s;
		draw->AddText(font, f_small, {cx - V2TextSize(font, f_small, dots).x * 0.5f, y}, c_dim, dots);
		y += f_small + 20.0f * s;
	}
	if (!p.title.empty()) {
		const float cw = p.clock.empty() ? 0.0f : V2TextSize(font, f_desc, p.clock.c_str()).x;
		if (cw > 0.0f) draw->AddText(font, f_desc, {right - cw, y + (f_head - f_desc) * 0.5f}, c_grey, p.clock.c_str());
		const std::string title = V2Fit(font, f_head, p.title, inner - (cw > 0.0f ? cw + 32.0f * s : 0.0f));
		draw->AddText(font, f_head, {left, y}, c_text, title.c_str());
		y += f_head + 14.0f * s;
	}
	for (const auto& line: p.header) {
		draw->AddText(font, f_small, {left, y}, c_grey, line.c_str(), nullptr, inner);
		y += V2TextSize(font, f_small, line.c_str(), inner).y + 8.0f * s;
	}
	y += 10.0f * s;

	// Button prompts: the icon in the label's colour, then the label.
	const uint64_t hold_since = g_reset_since.load(std::memory_order_acquire);
	const float    hold       = hold_since == 0 ? 0.0f
	                            : std::min(static_cast<float>(SDL_GetTicksNS() - hold_since) / static_cast<float>(kResetHoldNs), 1.0f);
	const auto draw_prompts = [&](const std::vector<V2Prompt>& list, float px, float py, float size, ImU32 col, float gap) {
		for (const auto& pr: list) {
			const bool tri = pr.icon == V2Icon::Triangle;
			if (tri) px += size * 0.25f; // room for the hold ring, kept also when it is not drawn (no jump)
			if (tri && hold > 0.0f) {    // the hold's progress: a ring filling clockwise from the top
				const ImVec2 c(px + size * 0.425f, py + size * 0.5f);
				constexpr float kPi = 3.14159265f;
				const float     rr  = size * 0.64f, a0 = -kPi * 0.5f;
				draw->PathArcTo(c, rr, a0, a0 + 2.0f * kPi * hold, 48);
				draw->PathStroke(c_text, ImDrawFlags_None, std::max(0.1f * size, 2.0f));
			}
			px += V2DrawIcon(draw, font, pr.icon, {px, py}, size, col) + size * (tri ? 0.55f : 0.3f);
			draw->AddText(font, size, {px, py}, col, pr.label.c_str());
			px += V2TextSize(font, size, pr.label.c_str()).x + gap;
		}
	};

	// Fixed areas from the bottom: button bar, description (4 lines), status lines.
	const float bar_h    = f_small + 24.0f * s;
	const float desc_h   = f_desc * 1.2f * 3.0f + 24.0f * s; // three lines (the design's two cut most notes short)
	float       status_h = 0.0f;
	for (const auto& l: p.status) status_h += V2TextSize(font, f_small, l.c_str(), inner).y + 6.0f * s;
	for (const auto& l: p.warn) status_h += V2TextSize(font, f_small, l.c_str(), inner).y + 6.0f * s;
	if (status_h > 0.0f) status_h += 16.0f * s;
	const float bottom    = y0 + h - pad * 0.6f;
	const float bar_y     = bottom - bar_h;
	const float desc_y    = bar_y - desc_h;
	const float status_y  = desc_y - status_h;
	const float list_top  = y;
	const float list_h    = std::max(status_y - list_top, 120.0f * s);
	// A page with a detail line under its labels (Trophies, the game's settings) gets taller rows.
	const bool  two_line  = std::any_of(p.rows.begin(), p.rows.end(), [](const V2Row& r) { return !r.detail.empty(); });
	const float row_h     = (two_line ? 156.0f : 132.0f) * s;
	const int   visible   = std::max(1, static_cast<int>(list_h / row_h));

	// Scrolling: the focus stays two rows from the edges when the list is longer than the room.
	static int first = 0;
	if (n <= visible) {
		first = 0;
	} else {
		if (sel - 2 < first) first = sel - 2;
		if (sel + 2 > first + visible - 1) first = sel + 2 - visible + 1;
		first = std::clamp(first, 0, n - visible);
	}
	const bool  bar      = n > visible;
	const float row_w    = inner - (bar ? 24.0f * s : 0.0f);
	int         decodes  = 2; // trophy icons decoded this frame at most
	for (int i = first; i < std::min(n, first + visible); i++) {
		const V2Row& r   = p.rows[static_cast<size_t>(i)];
		const float  ry  = list_top + static_cast<float>(i - first) * row_h;
		const bool   foc = i == sel && !r.heading;
		if (r.heading) {
			draw->AddText(font, f_small, {left, ry + row_h - f_small - 22.0f * s}, c_grey, r.label.c_str());
			continue;
		}
		if (foc) {
			draw->AddRectFilled({left - 12.0f * s, ry + 6.0f * s}, {left + row_w + 12.0f * s, ry + row_h - 6.0f * s}, IM_COL32(255, 255, 255, 34), 12.0f * s);
			draw->AddRectFilled({left - 12.0f * s, ry + 14.0f * s}, {left - 4.0f * s, ry + row_h - 14.0f * s}, c_accent, 4.0f * s);
		}
		// Value with its arrows (an arrow only on a side that can step), a submenu's ">", the marks.
		std::string val = r.value;
		if (r.staged) val = "\xe2\x80\xa2 " + val; // (bullet, amber below)
		const float arrow_w = V2TextSize(font, f_body, "<  ").x;
		float       vx      = left + row_w;
		const float vy      = ry + (row_h - f_body) * 0.5f;
		const ImU32 vcol    = !r.enabled || r.greyed ? c_dim : r.staged ? c_amber : c_value;
		if (r.submenu && !r.can_left && !r.can_right) {
			vx -= V2TextSize(font, f_body, ">").x;
			draw->AddText(font, f_body, {vx, vy}, c_grey, ">");
			vx -= 24.0f * s;
		} else if (r.step) {
			vx -= V2TextSize(font, f_body, ">").x;
			if (r.can_right && r.enabled) draw->AddText(font, f_body, {vx, vy}, c_value, ">");
			vx -= 18.0f * s;
		}
		// The label keeps its whole width when label and value fit side by side; else the value gets at least half of
		// the room, and each is cut with an ellipsis.
		const char* mark     = "\xe2\x86\xbb"; // (anticlockwise arrow: next start, after the label; the values stay aligned)
		const float mark_w   = r.next ? V2TextSize(font, f_body, mark).x + 16.0f * s : 0.0f;
		const bool  arrows   = r.step && !(r.submenu && !r.can_left && !r.can_right);
		const float icon_w   = r.grade > 0 ? std::round(96.0f * s) + 20.0f * s : 0.0f;
		const float avail    = vx - (left + 8.0f * s + icon_w) - 24.0f * s - mark_w - (arrows ? arrow_w : 0.0f);
		const float val_room = std::max(avail - V2TextSize(font, f_body, r.label.c_str()).x, avail * 0.5f);
		const std::string shown = val.empty() ? val : V2Fit(font, f_body, val, val_room);
		const float val_w    = shown.empty() ? 0.0f : V2TextSize(font, f_body, shown.c_str()).x;
		// A row with a detail line and a progress bar (a trophy's count): the value on the label's line, the bar across
		// the row under the detail line (label, detail and bar centred together).
		const bool  has_bar  = r.bar >= 0.0f && !r.detail.empty();
		const float bar_gap  = 14.0f * s, bar_h = 6.0f * s;
		const float ly2      = ry + (row_h - f_body - f_small - (has_bar ? bar_gap + bar_h : 0.0f)) * 0.5f;
		const bool  stacked  = has_bar && !shown.empty();
		const float val_y    = stacked ? ly2 : vy;
		const float val_r    = vx;
		vx -= val_w;
		if (!shown.empty()) draw->AddText(font, f_body, {vx, val_y}, vcol, shown.c_str());
		const float detail_r = vx - 16.0f * s; // where the detail line ends
		if (arrows) {
			vx -= arrow_w;
			if (r.can_left && r.enabled) draw->AddText(font, f_body, {vx, val_y}, c_value, "<");
		}
		// Label (and its detail line), cut to the room left of the value.
		float       lx     = left + 8.0f * s; // where the label starts (after a trophy row's icon)
		if (r.grade > 0) {
			static constexpr ImU32 kGrade[] = {IM_COL32(161, 225, 245, 255), IM_COL32(255, 207, 82, 255),
			                                   IM_COL32(211, 220, 232, 255), IM_COL32(211, 142, 91, 255)};
			const float  isz = std::round(96.0f * s);
			const ImVec2 i0(left + 4.0f * s, ry + (row_h - isz) * 0.5f), i1(i0.x + isz, i0.y + isz);
			ImTextureData* tex = r.image >= 0 ? V2TrophyIcon(r.image, static_cast<int>(isz), decodes) : nullptr;
			if (tex != nullptr) {
				draw->AddImageRounded(tex->GetTexRef(), i0, i1, {0, 0}, {1, 1}, IM_COL32(255, 255, 255, r.dim ? 110 : 255), 10.0f * s);
			} else {
				draw->AddRectFilled(i0, i1, IM_COL32(255, 255, 255, 16), 10.0f * s);
				if (r.image < 0) {
					const ImVec2 q = V2TextSize(font, f_head, "?");
					draw->AddText(font, f_head, {i0.x + (isz - q.x) * 0.5f, i0.y + (isz - q.y) * 0.5f}, c_grey, "?");
				}
			}
			draw->AddRect(i0, i1, (kGrade[r.grade - 1] & 0x00FFFFFFu) | (r.dim ? 0x50000000u : 0xC0000000u), 10.0f * s, 0, 3.0f * s);
			lx += isz + 20.0f * s;
		}
		const std::string label = V2Fit(font, f_body, r.label, vx - lx - 24.0f * s - mark_w);
		const ImU32       lcol  = r.enabled ? c_text : c_dim;
		const float       lw    = V2TextSize(font, f_body, label.c_str()).x;
		const float       ly    = r.detail.empty() ? vy : ly2;
		draw->AddText(font, f_body, {lx, ly}, lcol, label.c_str());
		if (r.next) draw->AddText(font, f_body, {lx + lw + 16.0f * s, ly}, lcol, mark);
		if (!r.detail.empty()) {
			const std::string detail = V2Fit(font, f_small, r.detail, detail_r - lx);
			draw->AddText(font, f_small, {lx, ly + f_body}, c_grey, detail.c_str());
		}
		if (has_bar) {
			const float bx0 = lx, bx1 = val_r, by = ly2 + f_body + f_small + bar_gap;
			draw->AddRectFilled({bx0, by}, {bx1, by + bar_h}, IM_COL32(255, 255, 255, 36), 3.0f * s);
			draw->AddRectFilled({bx0, by}, {bx0 + (bx1 - bx0) * std::clamp(r.bar, 0.0f, 1.0f), by + bar_h}, c_accent, 3.0f * s);
		}
	}
	if (bar) { // scroll bar
		const float bx    = left + inner - 6.0f * s;
		const float track = static_cast<float>(visible) * row_h;
		const float thumb = std::max(track * static_cast<float>(visible) / static_cast<float>(n), 40.0f * s);
		const float ty    = list_top + (track - thumb) * static_cast<float>(first) / static_cast<float>(n - visible);
		draw->AddRectFilled({bx - 3.0f * s, list_top}, {bx + 3.0f * s, list_top + track}, IM_COL32(255, 255, 255, 30), 3.0f * s);
		draw->AddRectFilled({bx - 5.0f * s, ty}, {bx + 5.0f * s, ty + thumb}, c_accent, 5.0f * s);
	}

	// Status, description (the focused row's, its reason when greyed), button bar.
	float sy = status_y + 8.0f * s;
	for (const auto& l: p.status) {
		draw->AddText(font, f_small, {left, sy}, c_grey, l.c_str(), nullptr, inner);
		sy += V2TextSize(font, f_small, l.c_str(), inner).y + 6.0f * s;
	}
	for (const auto& l: p.warn) {
		draw->AddText(font, f_small, {left, sy}, c_amber, l.c_str(), nullptr, inner);
		sy += V2TextSize(font, f_small, l.c_str(), inner).y + 6.0f * s;
	}
	draw->AddLine({left, desc_y + 4.0f * s}, {right, desc_y + 4.0f * s}, IM_COL32(255, 255, 255, 40), 2.0f * s);
	if (sel >= 0) { // up to three lines, word-wrapped; text past the third line ends it with an ellipsis
		const std::string& d     = p.rows[static_cast<size_t>(sel)].desc;
		const char*        at    = d.c_str();
		const char*        end   = at + d.size();
		float              ly    = desc_y + 18.0f * s;
		const float        ellw  = V2TextSize(font, f_desc, "\xe2\x80\xa6").x;
		for (int line = 0; line < 3 && at < end; line++) {
			const char* wrap = font->CalcWordWrapPosition(f_desc, at, end, inner);
			if (wrap == at) wrap = at + 1; // (a word wider than the panel)
			if (line == 2 && wrap < end) { // the last line and more text: cut it to fit "…"
				wrap = font->CalcWordWrapPosition(f_desc, at, end, inner - ellw);
				std::string cut(at, wrap);
				while (!cut.empty() && cut.back() == ' ') cut.pop_back();
				cut += "\xe2\x80\xa6";
				draw->AddText(font, f_desc, {left, ly}, c_grey, cut.c_str());
				break;
			}
			draw->AddText(font, f_desc, {left, ly}, c_grey, at, wrap);
			at = wrap;
			while (at < end && (*at == ' ' || *at == '\n')) at++;
			ly += f_desc * 1.2f;
		}
	}
	if (p.prompts.empty()) { // (a dialog has its prompts in the body)
		std::vector<V2Prompt> bar {{V2Icon::Cross, "Select"}, {V2Icon::Circle, "Back"}};
		if (StagedNow().Count() > 0 && state.page == Page::Settings) bar.push_back({V2Icon::Square, "Apply"});
		if (sel >= 0 && p.rows[static_cast<size_t>(sel)].reset) bar.push_back({V2Icon::Triangle, "Default (hold)"});
		draw_prompts(bar, left, bar_y + 12.0f * s, f_small, c_grey, 40.0f * s);
		if (p.tabs) { // L1 R1 Tab at the right end of the bar
			const float lw = V2TextSize(font, f_small * 0.55f, "L1").x + f_small * 0.6f;
			float       tx = right - (2.0f * lw + 8.0f * s + V2TextSize(font, f_small, " Tab").x);
			tx += V2DrawIcon(draw, font, V2Icon::L1, {tx, bar_y + 12.0f * s}, f_small, c_grey) + 8.0f * s;
			tx += V2DrawIcon(draw, font, V2Icon::R1, {tx, bar_y + 12.0f * s}, f_small, c_grey);
			draw->AddText(font, f_small, {tx, bar_y + 12.0f * s}, c_grey, " Tab");
		}
	}
	ImGui::End();
}

} // namespace

bool ProcessGameMenuInput(const SDL_Event& event) {
	if (g_repeat_event != 0 && event.type == g_repeat_event && event.user.code == kKeepTick) { // the keep dialog's second
		bool     active   = false;
		uint64_t deadline = 0;
		{
			std::scoped_lock lock(g_stage_mutex);
			active   = g_keep.active;
			deadline = g_keep.deadline_ns;
		}
		if (!active) {
			KeepTimerStop();
		} else if (SDL_GetTicksNS() >= deadline) {
			KeepResolve(false); // no answer: Revert
		} else {
			g_revision.fetch_add(1, std::memory_order_acq_rel); // the countdown on screen
		}
		return true;
	}
	if (g_repeat_event != 0 && event.type == g_repeat_event && event.user.code == kResetTick) { // Triangle held 0.5 s
		V2ResetFire(event);
		return true;
	}
	if (g_repeat_event != 0 && event.type == g_repeat_event) { // menu V2: a held D-pad direction's repeat
		if (!GameMenuOpen() || g_held.load() != event.user.code) {
			return true;
		}
		switch (static_cast<SDL_GamepadButton>(event.user.code - 1)) {
			case SDL_GAMEPAD_BUTTON_DPAD_UP: return V2Navigate(-1, 0, false, false, true);
			case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return V2Navigate(1, 0, false, false, true);
			case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return V2LeftRightRepeats(GetState()) ? V2Navigate(0, -1, false, false, true) : true;
			case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return V2LeftRightRepeats(GetState()) ? V2Navigate(0, 1, false, false, true) : true;
			default: return true;
		}
	}
	// The question of a pad that joins is that pad's to answer, and goes with it. The others and the keyboard can only take
	// it away (Circle, PS; Escape, F10): it holds back everybody's input.
	if (const MenuState st = GetState(); st.page == Page::PadJoin) {
		if (event.type == SDL_EVENT_GAMEPAD_REMOVED && static_cast<int>(event.gdevice.which) == st.pad) {
			SetState(g_join_back);
			return false;
		}
		if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && static_cast<int>(event.gbutton.which) != st.pad) {
			if (event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST || event.gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE) {
				SetState(g_join_back);
			}
			return true;
		}
		if (event.type == SDL_EVENT_KEY_DOWN && event.key.key != SDLK_ESCAPE && event.key.key != SDLK_F10) {
			return true;
		}
	}
	// menu V2: the touch pad and the motion sensors are the menu's too while it is open (the game had them at rest
	// from the moment it opened: TakeGameMenuPadSync).
	if (GameMenuOpen() &&
	    (event.type == SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN || event.type == SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION ||
	     event.type == SDL_EVENT_GAMEPAD_TOUCHPAD_UP || event.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE)) {
		return true;
	}
	if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
		const bool down   = event.gbutton.down;
		const auto button = static_cast<SDL_GamepadButton>(event.gbutton.button);
		if (button == SDL_GAMEPAD_BUTTON_BACK) {
			g_back_down = down;
		} else if (button == SDL_GAMEPAD_BUTTON_START) {
			g_start_down = down;
		}
		if (!down && g_held.load() == static_cast<int>(button) + 1) {
			HoldStop();
		}
		if (!down && button == SDL_GAMEPAD_BUTTON_NORTH) {
			V2ResetCancel(); // (released before 0.5 s: no reset)
		}
		if (!down) {
			return false; // releases go on to the game: nothing stays held there
		}
		Libs::Controller::PadUsed(static_cast<int>(event.gbutton.which));
		const bool combination = (button == SDL_GAMEPAD_BUTTON_BACK && g_start_down) ||
		                         (button == SDL_GAMEPAD_BUTTON_START && g_back_down);
		if (button == SDL_GAMEPAD_BUTTON_GUIDE || combination) {
			const int pad = static_cast<int>(event.gbutton.which);
			const MenuState now = GetState();
			if (now.page != Page::PadJoin && Libs::Controller::PadsJoin() && Libs::Controller::PadPlayer(pad) < 0) {
				if (now.page != Page::Closed && now.page != Page::Main && now.page != Page::Settings) {
					return true; // (a question or a page of its own is open: not this pad's to close)
				}
				g_join_back = now;
				MenuState s;
				s.page = Page::PadJoin;
				s.pad  = pad;
				SetState(s);
				return true;
			}
			if (GameMenuOpen()) {
				CloseMenu();
			} else {
				V2MenuOpened();
				SetState({Page::Main, 0});
			}
			return true;
		}
		if (button == SDL_GAMEPAD_BUTTON_WEST && GameMenuOpen()) { // Square: Apply the page's staged rows
			if (const MenuState st = GetState(); st.page == Page::Settings && StagedNow().Count() > 0) {
				ApplyStaged(st);
			}
			return true;
		}
		if (GameMenuOpen()) { // L1 / R1: tabs; Triangle: hold to reset the row
			if (button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER || button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) {
				V2TabStep(button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER ? -1 : 1);
				return true;
			}
			if (button == SDL_GAMEPAD_BUTTON_NORTH) {
				V2ResetArm();
				return true;
			}
		}
		if (GameMenuOpen() &&
		    (button == SDL_GAMEPAD_BUTTON_DPAD_UP || button == SDL_GAMEPAD_BUTTON_DPAD_DOWN ||
		     ((button == SDL_GAMEPAD_BUTTON_DPAD_LEFT || button == SDL_GAMEPAD_BUTTON_DPAD_RIGHT) && V2LeftRightRepeats(GetState())))) {
			HoldStart(button); // (before the step: the step may leave the page, the repeat then checks the page again)
		}
		switch (button) {
			case SDL_GAMEPAD_BUTTON_DPAD_UP: return V2Navigate(-1, 0, false, false);
			case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return V2Navigate(1, 0, false, false);
			case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return V2Navigate(0, -1, false, false);
			case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return V2Navigate(0, 1, false, false);
			case SDL_GAMEPAD_BUTTON_SOUTH: return V2Navigate(0, 0, true, false);
			case SDL_GAMEPAD_BUTTON_EAST: return V2Navigate(0, 0, false, true);
			default: return GameMenuOpen();
		}
	}
	if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
		return GameMenuOpen();
	}
	// A key the menu took on its way down is the menu's on its way up too: the game must not see a lone release
	// (Yotei opened its own pause menu from the Enter/arrow releases of a menu session).
	static std::array<bool, SDL_SCANCODE_COUNT> taken {};
	if (event.type == SDL_EVENT_KEY_UP && event.key.key == SDLK_R) {
		V2ResetCancel();
	}
	if (event.type == SDL_EVENT_KEY_UP && event.key.scancode < SDL_SCANCODE_COUNT && taken[event.key.scancode]) {
		taken[event.key.scancode] = false;
		return true;
	}
	if (event.type == SDL_EVENT_KEY_DOWN && event.key.scancode < SDL_SCANCODE_COUNT &&
	    (event.key.key == SDLK_F10 || GameMenuOpen())) {
		taken[event.key.scancode] = true;
	}
	if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_F10) {
		if (!event.key.repeat) {
			if (GameMenuOpen()) {
				CloseMenu();
			} else {
				V2MenuOpened();
				SetState({Page::Main, 0});
			}
		}
		return true;
	}
	if (event.type == SDL_EVENT_KEY_DOWN && GameMenuOpen()) {
		const bool repeat = event.key.repeat;
		if (repeat) { // a held key: no repeated confirm / back, no repeated step on a row that does not clamp
			const bool lr = event.key.key == SDLK_LEFT || event.key.key == SDLK_RIGHT;
			if ((lr && !V2LeftRightRepeats(GetState())) || !(lr || event.key.key == SDLK_UP || event.key.key == SDLK_DOWN)) {
				return true;
			}
		}
		switch (event.key.key) {
			case SDLK_UP: return V2Navigate(-1, 0, false, false, repeat);
			case SDLK_DOWN: return V2Navigate(1, 0, false, false, repeat);
			case SDLK_LEFT: return V2Navigate(0, -1, false, false, repeat);
			case SDLK_RIGHT: return V2Navigate(0, 1, false, false, repeat);
			case SDLK_RETURN:
			case SDLK_KP_ENTER: return V2Navigate(0, 0, true, false);
			case SDLK_ESCAPE:
			case SDLK_BACKSPACE: return V2Navigate(0, 0, false, true);
			case SDLK_SPACE: // menu V2: Apply, as Square
				if (const MenuState st = GetState(); st.page == Page::Settings && StagedNow().Count() > 0) {
					ApplyStaged(st);
				}
				return true;
			case SDLK_Q: // menu V2: tabs, as L1 / R1; R held: reset, as Triangle
			case SDLK_E:
				if (!repeat) V2TabStep(event.key.key == SDLK_Q ? -1 : 1);
				return true;
			case SDLK_R:
				if (!repeat) V2ResetArm();
				return true;
			default: return true;
		}
	}
	return false;
}

// The menu file's move to the image pipeline's keys (Picture::Control::MigrateMenu): once, at the first overlay frame,
// before the menu reads the file. The file as it was is kept once as <file>.bak-imagepipeline. The run script read the
// old lines for this start: the engine reads them the same way (PostFx: Picture::Control::StartSharpen).
void MigrateMenuFile() {
	const char* path = std::getenv("KYTY_MENU_SETTINGS");
	if (path == nullptr || path[0] == '\0') return;
	Picture::Control::MenuLines lines;
	std::string                 raw;
	FILE*                       f = std::fopen(path, "r");
	if (f == nullptr) return;
	char line[512];
	while (std::fgets(line, sizeof(line), f) != nullptr && lines.size() < 256) {
		raw += line;
		std::string l(line);
		while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
		if (l.empty()) continue;
		const auto eq = l.find('=');
		if (eq == std::string::npos) continue; // (not a KEY=value line: dropped, as SaveMenuChoiceNow does)
		lines.emplace_back(l.substr(0, eq), l.substr(eq + 1));
	}
	std::fclose(f);
	// A former render preset becomes a Scale step only where the PS5 render height is known: from the title's profile (its
	// startup_render_presets.game_lines), by the run script. Elsewhere it stays.
	const char* own = std::getenv("KYTY_MENU_GAME_LINES");
	if (!Picture::Control::MigrateMenu(&lines, own != nullptr ? std::atoi(own) : 0)) return;
	const std::string bak = std::string(path) + ".bak-imagepipeline";
	std::error_code   ec;
	if (!std::filesystem::exists(bak, ec)) {
		if (FILE* b = std::fopen(bak.c_str(), "w")) {
			std::fputs(raw.c_str(), b);
			std::fclose(b);
		}
	}
	const std::string tmp = std::string(path) + ".new";
	if (FILE* o = std::fopen(tmp.c_str(), "w")) {
		for (const auto& [k, v]: lines) std::fprintf(o, "%s=%s\n", k.c_str(), v.c_str());
		if (std::fclose(o) == 0 && std::rename(tmp.c_str(), path) == 0) {
			std::scoped_lock lock(g_next_mutex);
			g_next.loaded = false; // (read again)
			std::fprintf(stderr, "game menu: menu file moved to the image pipeline's keys (old file: %s)\n", bak.c_str());
		}
	}
}

// The plan file (image-pipeline-design.md section 7): what the image pipeline resolved for this title, as JSON
// (Picture::Control::PlanJson), for the Decky plugin's game page: $XDG_STATE_HOME (else ~/.local/state)
// /KytyPS5-Native/plan/<title id>.json, one file per title, overwritten. Checked every 5 s from 10 s after the first
// overlay frame (the title's profile and render size are known by then) and at once after an Apply; written only when
// it changed.
std::string PlanPath(const std::string& id) {
	std::string dir;
	if (const char* x = std::getenv("XDG_STATE_HOME"); x != nullptr && x[0] == '/') {
		dir = x;
	} else if (const char* h = std::getenv("HOME"); h != nullptr && h[0] == '/') {
		dir = std::string(h) + "/.local/state";
	} else {
		return "";
	}
	for (const char ch: id) {
		if (!std::isalnum(static_cast<unsigned char>(ch))) return ""; // (a title ID only: no path from elsewhere)
	}
	return id.empty() ? "" : dir + "/KytyPS5-Native/plan/" + id + ".json";
}
// A lasting fallback (gaps.md G66): its row set back to what runs, so the menu and the next start show what runs.
// Not a row the env file sets (it wins at every start: left as it is, the dialog says so). What runs is also what the
// restart count starts from (g_next0).
std::vector<std::string> FallbackSetBack(const IP::Fallback& f) {
	using namespace NativeUpscaler;
	const IP::RowKey k     = IP::FallbackRow(f.row);
	const std::string name = k == IP::RowKey::Count ? std::string() : IP::RowLabel(k);
	std::vector<std::string> out;
	if (k == IP::RowKey::Count) return out;
	if ((IP::EnvSetRows(std::getenv("KYTY_ENV_FILE_KEYS")) & (1u << static_cast<unsigned>(k))) != 0) {
		out.push_back(name + " is fixed for this game in its settings file and stays as it is.");
		return out;
	}
	bool       done = false;
	const auto set  = [](std::string NextStart::*field, const std::string& value) {
		std::scoped_lock lock(g_next_mutex);
		g_next.*field  = value;
		g_next0.*field = value;
	};
	if (k == IP::RowKey::Upscaler) {
		for (int i = 0; i < static_cast<int>(UpscalerKind::Count); i++) {
			const auto u = static_cast<UpscalerKind>(i);
			if (f.running != UpscalerName(u)) continue;
			if (CurrentSettings().upscaler != u) { // (what runs already gets no line of its own: a title default stays one)
				ApplySettings({.upscaler = u});
				g_user_set.fetch_or(kUserUpscaler);
			}
			std::scoped_lock lock(g_stage_mutex);
			g_staged.up = false;
			done        = true;
		}
	} else if (const auto v = IP::FallbackRunningValue(f); v.first) {
		NextStartChoice(); // (loaded before a change)
		if (k == IP::RowKey::FrameGen) {
			SetFrameGen(IP::FrameGenOfKey(v.second));
			{
				std::scoped_lock lock(g_next_mutex);
				g_next.framegen.clear();
			}
			std::scoped_lock lock(g_stage_mutex);
			g_staged.fg = false;
			g_user_set.fetch_or(kUserFrameGen);
			done = true;
		} else if (const auto presets = RenderChoices(); k == IP::RowKey::Render && RrWhich() == RrBackend::None && presets.size() > 1) {
			// (no backend: the Render row is the preset's, Picture::Control::TitleCaps::preset_rows)
			const int  h  = v.second.rfind("fixed:", 0) == 0 ? std::atoi(v.second.c_str() + 6) : 0; // (0: the game's own size)
			const auto it = std::find_if(presets.begin(), presets.end(), [h](const std::string& p) { return PresetHeightOf(p) == h; });
			if (h == 0 || it != presets.end()) {
				set(&NextStart::preset, h == 0 ? std::string() : *it);
				set(&NextStart::render, ""); // (no row here writes that line, and the run script puts it before the preset's)
				done = true;
			}
		} else {
			if (k == IP::RowKey::Source) set(&NextStart::source, v.second);
			if (k == IP::RowKey::Output) set(&NextStart::output, v.second);
			if (k == IP::RowKey::HlxBackend) set(&NextStart::hlx_backend, v.second);
			if (k == IP::RowKey::Render) set(&NextStart::render, v.second);
			done = true;
		}
	}
	if (done) {
		SaveMenuChoice();
		out.push_back(name + " is now set to " + f.running + ".");
		std::fprintf(stderr, "game menu: fallback %s: row set back to what runs (%s)\n", f.row.c_str(), f.running.c_str());
	} else if (k == IP::RowKey::Upscaler) { // (what runs is not one of the options; with the game's own chosen the reason says what to do)
		if (const auto u = CurrentSettings().upscaler; u != UpscalerKind::Game) out.push_back(name + " stays set to " + UpscalerName(u) + ".");
	} else {
		out.push_back(name + " stays set to " + f.asked + ".");
	}
	if (k == IP::RowKey::Upscaler) ClearRefusal(); // (said: the row shows what is chosen again)
	g_revision.fetch_add(1, std::memory_order_acq_rel);
	return out;
}

// Fallbacks (G47): the plan file is written again on each report. A lasting one (IP::FallbackLasting) that is still
// there 2 s later opens a dialog with OK once per run, over the game or the menu page (not over another dialog), and
// its row is set back to what runs (G66). A pause that ends by itself gets neither: the status line says it. Nor does one
// without a row in the menu ("hdr", "present_mode", "framegen_hud"): HDR refused by the display and a HUD that moves with the scene are short notices.
void FallbackNoticeTick() {
	static unsigned seen = 0;
	if (const unsigned rev = IP::RunningFallbacks().Revision(); rev != seen) {
		seen = rev;
		g_plan_dirty.store(true);
	}
	static std::vector<std::string>                      told;    // (bounded: 64)
	static std::vector<std::pair<std::string, uint64_t>> waiting; // key, first seen
	const auto key_of = [](const IP::Fallback& f) { return f.row + "|" + f.asked + "|" + f.running; };
	const auto tell   = [](const std::string& key) {
		if (told.size() >= 64) told.erase(told.begin());
		told.push_back(key);
	};
	{
		std::vector<std::string> again;
		{
			std::scoped_lock lock(g_stage_mutex);
			again.swap(g_fallback_again);
		}
		// (not one the run script reported at the start and still in the list: it would be told again)
		const auto& start = StartFallbacks();
		std::erase_if(told, [&](const std::string& t) {
			return std::any_of(again.begin(), again.end(), [&](const std::string& a) { return t.starts_with(a); }) &&
			       std::none_of(start.begin(), start.end(), [&](const auto& f) { return !StartFallbackOver(f) && t == key_of(f); });
		});
	}
	const uint64_t now = SDL_GetTicksNS();
	const auto     all = FallbacksNow();
	std::vector<std::pair<std::string, uint64_t>> still;
	const IP::Fallback* ready = nullptr;
	for (const auto& f: all) {
		if (!IP::FallbackLasting(f)) continue;
		const std::string key = key_of(f);
		if (std::find(told.begin(), told.end(), key) != told.end()) continue;
		auto it = std::find_if(waiting.begin(), waiting.end(), [&](const auto& w) { return w.first == key; });
		const uint64_t since = it != waiting.end() ? it->second : now;
		if (IP::FallbackRow(f.row) == IP::RowKey::Count && now - since >= 2000000000ull) {
			tell(key);
			if (f.row == "hdr" && f.source == "kyty") NotifySystemMessage("HDR changed", IP::FallbackText(f)); // (the start's: the run script said it)
			if (f.row == "framegen_hud") NotifySystemMessage("Frame generation", IP::FallbackText(f));
			continue;
		}
		still.emplace_back(key, since);
		if (ready == nullptr && now - since >= 2000000000ull) ready = &f;
	}
	waiting = std::move(still);
	if (ready == nullptr) return;
	const MenuState st = GetState();
	if (st.page != Page::Closed && st.page != Page::Main && st.page != Page::Settings) return; // (after the other dialog)
	tell(key_of(*ready));
	g_fb_shown.f     = *ready;
	g_fb_shown.lines = FallbackSetBack(*ready);
	g_fb_back        = st;
	g_unasked_since  = SDL_GetTicksNS();
	std::fprintf(stderr, "game menu: fallback dialog: %s: %s\n", ready->row.c_str(), IP::FallbackText(*ready).c_str());
	SetState({Page::FallbackAsk});
}
void PlanFileTick() {
	using Clock = std::chrono::steady_clock;
	static Clock::time_point first {}, last {};
	static std::string       written; // the last content (without its time)
	const auto               now = Clock::now();
	if (first == Clock::time_point {}) first = now;
	const bool dirty = g_plan_dirty.exchange(false);
	if (!dirty && (now - first < std::chrono::seconds(10) || now - last < std::chrono::seconds(5))) return;
	last                 = now;
	const auto&       t  = RunningTitle();
	const std::string to = PlanPath(t.id);
	if (to.empty()) return;
	const V2Image     im      = V2ImageNow(false);
	const std::string status  = IP::StatusLine(im.plan_run, im.caps, im.run, im.disp); // (what ran: Decky shows it after the game)
	const std::string content = IP::PlanJson(im.plan, im.caps, im.want, im.disp, 0, &status);
	if (content == written) return;
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(to).parent_path(), ec);
	const std::string tmp = to + ".new";
	if (FILE* f = std::fopen(tmp.c_str(), "w")) {
		std::fputs(IP::PlanJson(im.plan, im.caps, im.want, im.disp, static_cast<long long>(std::time(nullptr)), &status).c_str(), f);
		if (std::fclose(f) == 0 && std::rename(tmp.c_str(), to.c_str()) == 0) written = content;
	}
}

namespace {
// KYTY_FALLBACK_TICK: 0 = only from the overlay's frame, 1 (default) = also from presents and direct flips,
// 2 = from a thread of its own (kyty-menu-tick), nothing on the frame path.
int IdleTickMode() noexcept {
	static const int mode = [] {
		const char* e = std::getenv("KYTY_FALLBACK_TICK");
		if (e != nullptr && std::strcmp(e, "0") == 0) {
			std::fprintf(stderr, "game menu: KYTY_FALLBACK_TICK=0: fallbacks are ticked only while an overlay shows\n");
			return 0;
		}
		if (e != nullptr && std::strcmp(e, "2") == 0) {
			std::fprintf(stderr, "game menu: KYTY_FALLBACK_TICK=2: fallbacks are ticked from a thread of their own\n");
			return 2;
		}
		return 1;
	}();
	return mode;
}

// The cost of GameMenuTick (under its mutex): one line per 10 s when a tick took 2 ms or more, or every 10 s with
// KYTY_FALLBACK_TICK_LOG=1. Parts: the upscaler's fallback check, the notice, the plan file.
struct TickCost {
	uint64_t since = 0, sum = 0, max = 0, part_max[3] = {0, 0, 0};
	unsigned n = 0;
};
void TickCostNote(TickCost& c, const uint64_t t[4]) noexcept {
	static const bool always = [] {
		const char* e = std::getenv("KYTY_FALLBACK_TICK_LOG");
		return e != nullptr && e[0] == '1';
	}();
	if (c.since == 0) c.since = t[0];
	const uint64_t all = t[3] - t[0];
	c.n++;
	c.sum += all;
	c.max  = std::max(c.max, all);
	for (int i = 0; i < 3; i++) c.part_max[i] = std::max(c.part_max[i], t[i + 1] - t[i]);
	if (t[3] - c.since < 10000000000ull) return;
	if (always || c.max >= 2000000ull) {
		const int   mode  = IdleTickMode();
		const auto  ms    = [](uint64_t ns) { return static_cast<double>(ns) / 1e6; };
		std::fprintf(stderr,
		             "game menu: tick: %u in %.1f s, mean %.3f ms, max %.3f ms (fallback check %.3f, notice %.3f, plan file %.3f), %s\n",
		             c.n, ms(t[3] - c.since) / 1000.0, ms(c.sum) / c.n, ms(c.max), ms(c.part_max[0]), ms(c.part_max[1]),
		             ms(c.part_max[2]),
		             mode == 2 ? "own thread" : mode == 1 ? "frame path and overlay frames" : "overlay frames only");
	}
	c = {};
}
} // namespace

void GameMenuIdleTick() noexcept {
	const int mode = IdleTickMode();
	if (mode == 0) return;
	if (mode == 2) {
		static std::once_flag started;
		std::call_once(started, [] {
			std::thread([] {
				pthread_setname_np(pthread_self(), "kyty-menu-tick");
				for (;;) {
					std::this_thread::sleep_for(std::chrono::milliseconds(250));
					GameMenuTick();
				}
			}).detach(); // (the process ends through quick_exit: emulator.cpp)
		});
		return;
	}
	static std::atomic<uint64_t> last {0};
	const uint64_t               now = SDL_GetTicksNS();
	uint64_t                     l   = last.load(std::memory_order_relaxed);
	if (now - l < 250000000ull || !last.compare_exchange_strong(l, now)) return;
	GameMenuTick();
}

void GameMenuTick() noexcept {
	static std::mutex            tick_mutex; // (the present thread, and GameMenuIdleTick from a direct flip or its thread)
	const std::unique_lock<std::mutex> tick(tick_mutex, std::try_to_lock);
	if (!tick.owns_lock()) return;
	static std::once_flag migrated;
	std::call_once(migrated, [] { MigrateMenuFile(); });
	static TickCost cost; // (tick_mutex)
	uint64_t        t[4];
	t[0] = SDL_GetTicksNS();
	NativeUpscaler::FallbackTick();
	t[1] = SDL_GetTicksNS();
	FallbackNoticeTick();
	t[2] = SDL_GetTicksNS();
	PlanFileTick();
	t[3] = SDL_GetTicksNS();
	TickCostNote(cost, t);
}

bool GameMenuWantsFrame() noexcept {
	return g_icon_pending.load(std::memory_order_acquire);
}

std::unique_ptr<ImTextureData> DecodeMenuIcon(const std::vector<std::byte>& png, int px) {
	return V2DecodeIcon(png, px);
}

bool GameMenuOpen() noexcept {
	return g_open.load(std::memory_order_acquire);
}

void SetGameMenuFont(ImFont* font) noexcept {
	g_menu_font = font;
}

ImFont* GameMenuFont() noexcept {
	return g_menu_font;
}

const RunningTitleInfo& RunningTitle() noexcept {
	static RunningTitleInfo info;
	if (!info.id.empty()) {
		return info;
	}
	std::string s;
	if (Loader::SystemContentParamSfoGetString("TITLE", &s)) {
		info.name.clear();
		for (size_t i = 0; i < s.size(); i++) {
			if (s.compare(i, 3, "\xe2\x84\xa2") == 0 || s.compare(i, 3, "\xe2\x80\x99") == 0) { // TM, right quote
				if (s[i + 2] == '\x99') info.name += '\'';
				i += 2;
			} else if (s.compare(i, 2, "\xc2\xae") == 0) { // (R)
				i += 1;
			} else {
				info.name += s[i] == '\n' ? ' ' : s[i];
			}
		}
		if (info.name.size() > 48) {
			size_t at = 45;
			while (at > 0 && (static_cast<unsigned char>(info.name[at]) & 0xC0u) == 0x80u) at--;
			info.name = info.name.substr(0, at) + "...";
		}
	}
	Loader::SystemContentParamSfoGetString("APP_VER", &info.version);
	Loader::SystemContentParamSfoGetString("TITLE_ID", &info.id);
	return info;
}

std::string ClockNow() {
	const std::time_t t = std::time(nullptr);
	std::tm           tm {};
#if defined(_WIN32)
	localtime_s(&tm, &t);
#else
	localtime_r(&t, &tm);
#endif
	char buffer[8];
	std::strftime(buffer, sizeof(buffer), "%H:%M", &tm);
	return buffer;
}

int TakeGameMenuPadSync() noexcept {
	return g_pad_sync.exchange(0, std::memory_order_acq_rel);
}

uint64_t GameMenuRevision() noexcept {
	return g_revision.load(std::memory_order_acquire) + Libs::Controller::PadRouterRevision() +
	       Profiles::Revision() + Loader::GraphicsSettings::Revision() + DeckyBundle::Revision() +
	       MakoModel::Revision() + NativeUpscaler::MenuBudgetChanges() + Vr::g_link_revision.load(std::memory_order_relaxed);
}

// The menu's font has no Asian scripts; the overlay's own one carries the system's fonts for them (AddSystemFontFallbacks). The one
// that lacks fewer of the text's characters.
static ImFont* V2FontFor(const std::string& text) {
	const auto missing = [&](ImFont* font) {
		int n = 0;
		for (const char* at = text.c_str(); *at != '\0';) {
			unsigned int c = 0;
			at += ImTextCharFromUtf8(&c, at, nullptr);
			n += c >= 0x20 && !font->IsGlyphInFont(static_cast<ImWchar>(c)) ? 1 : 0;
		}
		return n;
	};
	ImFont* font = g_menu_font != nullptr ? g_menu_font : ImGui::GetFont();
	if (const int lacks = missing(font); lacks > 0 && missing(ImGui::GetFont()) < lacks) font = ImGui::GetFont();
	return font;
}

int DrawSaveListCard(const std::string& title, const std::vector<SaveCardRow>& rows, int focus, const std::string& circle, vk::Extent2D extent) {
	const ImVec2 display(static_cast<float>(extent.width), static_cast<float>(extent.height));
	const float  s      = std::max(display.y / 2160.0f, 0.3f); // sizes for 4K, as in V2DrawCard
	const float  f_body = 56.0f * s, f_head = 72.0f * s, f_desc = 48.0f * s, f_small = 40.0f * s;
	const ImU32  c_text = IM_COL32(236, 238, 244, 255), c_grey = IM_COL32(160, 166, 180, 255), c_dim = IM_COL32(110, 114, 126, 255);
	auto*        bg     = ImGui::GetBackgroundDrawList();
	const int    n      = static_cast<int>(rows.size());
	focus               = std::clamp(focus, 0, std::max(n - 1, 0));
	// The font is chosen for what is on screen, not for hundreds of rows.
	constexpr int kShown = 6;
	const int     shown  = std::min(n, kShown);
	const int     first  = std::clamp(focus - shown / 2, 0, n - shown);
	std::string   all;
	for (int i = first; i < first + shown; i++) all += rows[static_cast<size_t>(i)].title + rows[static_cast<size_t>(i)].sub_title;
	all += rows[static_cast<size_t>(focus)].detail;
	ImFont*     font = V2FontFor(all);
	const float cw   = std::min(1900.0f * s, display.x * 0.9f), cpad = 64.0f * s, tw = cw - 2.0f * cpad;
	const float rh   = f_body + f_small + 52.0f * s, gap = 12.0f * s;
	const float dh   = 3.0f * f_small * 1.25f; // the details: three lines
	const float ch   = cpad + f_head + 32.0f * s + static_cast<float>(shown) * (rh + gap) + 20.0f * s + dh + 24.0f * s + f_small + cpad;
	const ImVec2 c0((display.x - cw) * 0.5f, (display.y - ch) * 0.5f);
	DimBehind(bg, display, 150);
	V2PanelShadow(bg, c0, {c0.x + cw, c0.y + ch}, 28.0f * s, s);
	bg->AddRectFilled(c0, {c0.x + cw, c0.y + ch}, IM_COL32(22, 25, 33, 248), 28.0f * s);
	bg->AddRect(c0, {c0.x + cw, c0.y + ch}, IM_COL32(255, 255, 255, 28), 28.0f * s, 0, 2.0f * s);
	const float x  = c0.x + cpad;
	float       cy = c0.y + cpad;
	bg->AddText(font, f_head, {x, cy}, c_text, V2Fit(font, f_head, title, tw * 0.8f).c_str());
	if (n > shown) {
		const std::string at = std::to_string(focus + 1) + " / " + std::to_string(n);
		bg->AddText(font, f_desc, {x + tw - V2TextSize(font, f_desc, at.c_str()).x, cy + (f_head - f_desc) * 0.5f}, c_dim, at.c_str());
	}
	cy += f_head + 32.0f * s;
	const ImVec2 mouse   = ImGui::GetIO().MousePos;
	int          hovered = -1;
	for (int i = first; i < first + shown; i++) {
		const auto&  r = rows[static_cast<size_t>(i)];
		const ImVec2 a(x - 24.0f * s, cy), b(x + tw + 24.0f * s, cy + rh);
		const bool   on = i == focus;
		bg->AddRectFilled(a, b, IM_COL32(255, 255, 255, on ? 64 : 16), 16.0f * s);
		if (on) bg->AddRect(a, b, c_text, 16.0f * s, 0, 3.0f * s);
		const float when = r.when.empty() ? 0.0f : V2TextSize(font, f_small, r.when.c_str()).x;
		const float ty   = cy + (rh - f_body - f_small - 12.0f * s) * 0.5f;
		bg->AddText(font, f_body, {x, ty}, on ? c_text : c_grey, V2Fit(font, f_body, r.title, tw - when - 32.0f * s).c_str());
		bg->AddText(font, f_small, {x + tw - when, ty + (f_body - f_small) * 0.5f}, c_grey, r.when.c_str());
		bg->AddText(font, f_small, {x, ty + f_body + 12.0f * s}, c_grey, V2Fit(font, f_small, r.sub_title, tw).c_str());
		if (mouse.x >= a.x && mouse.x < b.x && mouse.y >= a.y && mouse.y < b.y) hovered = i;
		cy += rh + gap;
	}
	cy += 20.0f * s;
	bg->PushClipRect({x, cy}, {x + tw, cy + dh}, true);
	bg->AddText(font, f_small, {x, cy}, c_grey, rows[static_cast<size_t>(focus)].detail.c_str(), nullptr, tw);
	bg->PopClipRect();
	cy += dh + 24.0f * s;
	std::vector<V2Prompt> hints {{V2Icon::Cross, "Select"}};
	if (!circle.empty()) hints.push_back({V2Icon::Circle, circle});
	float hx = x;
	for (const V2Prompt& h: hints) {
		hx += V2DrawIcon(bg, font, h.icon, {hx, cy}, f_small, c_grey) + f_small * 0.3f;
		bg->AddText(font, f_small, {hx, cy}, c_grey, h.label.c_str());
		hx += V2TextSize(font, f_small, h.label.c_str()).x + 32.0f * s;
	}
	return hovered;
}

MessageCardResult DrawMessageCard(const MessageCard& message, vk::Extent2D extent) {
	std::string all = message.text;
	for (const auto& b: message.buttons) all += b;
	ImFont* font = V2FontFor(all);
	V2Card card;
	card.lines  = {message.text};
	card.bright = true;
	card.focus  = message.focus;
	card.bar    = message.bar;
	card.scroll = message.scroll;
	for (const auto& b: message.buttons) card.buttons.push_back({b, std::nullopt});
	if (!message.buttons.empty()) card.hints.push_back({V2Icon::Cross, "Select"});
	if (!message.circle.empty()) card.hints.push_back({V2Icon::Circle, message.circle});
	const auto drawn = V2DrawCard(font,
	                              {static_cast<float>(extent.width), static_cast<float>(extent.height)}, card);
	return {drawn.hovered, drawn.max_scroll};
}

void DrawGameMenu(vk::Extent2D extent) {
	const MenuState state = GetState();
	V2IconHousekeep(state);
	if (state.page == Page::Closed) {
		return;
	}
	DrawGameMenuV2(extent, state);
}

} // namespace Libs::Graphics
