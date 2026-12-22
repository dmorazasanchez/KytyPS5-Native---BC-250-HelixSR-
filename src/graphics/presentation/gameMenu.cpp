#include "graphics/native_gpu/upscaler/pssrLive.h"
#include "graphics/presentation/gameMenu.h"

#include "common/emulatorConfig.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/presentation/exitVideo.h"
#include "loader/gamePatch.h"
#include "loader/keroseneProbe.h"
#include "loader/keroseneActions.h"
#include "loader/graphicsSettings.h"
#include "libs/controller.h"
#include "graphics/presentation/performanceOverlay.h"
#include "graphics/presentation/makoModel.h"
#include "graphics/presentation/window/makoFrameGen.h"
#include "graphics/presentation/window/makoVariant.h"
#include "imgui.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

namespace Libs::Graphics {

namespace {

enum class Page : uint8_t { Closed, Main, Graphics, Cheats, Upscaling, Controllers, ConfirmExit, Trainer };

enum MainItem : int { ItemResume, ItemMonitoring, ItemGraphics, ItemUpscaling, ItemCheats, ItemControllers, ItemExit, ItemTrainer, MainItemCount };
enum UpscalingItem : int { UpItemUpscaler, UpItemRender, UpItemFrameGen, UpItemFrameGenRes, UpItemBack, UpItemCount }; // resolution/preset: per-game settings, before launch
inline bool PssrLiveUpscalingMenu() { return NativeUpscaler::PssrLive::Status().enabled; }
inline bool LiveFgResRowVisible() { return PssrLiveUpscalingMenu() || NativeUpscaler::LiveFrameGenSession(); }
inline int UpscalingBackItem() { return LiveFgResRowVisible() ? static_cast<int>(UpItemBack) : static_cast<int>(UpItemFrameGenRes); }
enum ConfirmItem : int { ConfirmExitGame, ConfirmCancel, ConfirmItemCount };

struct MenuState {
	Page page     = Page::Closed;
	int  selected = 0;
	int  gfx_cat  = 0; // 0 = All categories, 1..N = specific game category
};

std::mutex            g_mutex;
MenuState             g_state;
std::atomic<bool>     g_open {false};
std::atomic<uint64_t> g_revision {0};
std::string g_cheat_message;
std::atomic<int> g_vehicle_model{0};

bool PickingVehicle(MenuState state) {
    if (state.page != Page::Trainer || state.gfx_cat < 0 || state.gfx_cat >= KK::category_count) return false;
    const auto& cat = KK::cats[state.gfx_cat];
    return state.selected >= 0 && state.selected < cat.count && cat.rows[state.selected].id == KK::SpawnBase;
}
void StepVehicle(int direction, bool group) {
    g_vehicle_model.store(KK::NextModel(g_vehicle_model.load(), direction, group));
    g_revision.fetch_add(1, std::memory_order_acq_rel);
}
// Window thread only: Share and Options held, for the combination.
bool g_back_down  = false;
bool g_start_down = false;

// Only the fingerprinted offline title may expose the local Kerosene port.
bool TrainerAvailable() {
    return Loader::KeroseneProbe::Status()!=0 && !Config::IsNetworkConnected() && !Config::PsnEmulationEnabled();
}
MenuState GetState() {
	std::scoped_lock lock(g_mutex);
	return g_state;
}

void SetState(MenuState state) {
	{
		std::scoped_lock lock(g_mutex);
		g_state = state;
	}
	g_open.store(state.page != Page::Closed, std::memory_order_release);
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

std::vector<size_t> FilteredGraphicsIndices(const Loader::GraphicsSettings::MenuSnapshot& snap, int cat) {
	std::vector<size_t> out;
	if (!snap.supported) return out;
	const std::string want = (cat > 0 && cat <= static_cast<int>(snap.categories.size()))
	                             ? snap.categories[static_cast<size_t>(cat - 1)]
	                             : std::string {};
	for (size_t i = 0; i < snap.settings.size(); ++i) {
		if (want.empty() || snap.settings[i].category == want) out.push_back(i);
	}
	return out;
}

struct ControllerRows {
	std::array<Controller::PadEntry, 8> pads {};
	int count = 0;
};

ControllerRows ReadControllerRows() {
	ControllerRows rows;
	rows.count = Controller::PadList(rows.pads.data(), static_cast<int>(rows.pads.size()));
	return rows;
}

void ActivateControllerRow(int selected, int direction) {
	const auto rows = ReadControllerRows();
	if (selected >= rows.count + 1) {
		if (direction == 0) SetState({Page::Main, ItemControllers});
		return;
	}
	if (selected == rows.count) {
		Controller::CycleKeyboardPlayer();
		return;
	}
	const auto& pad = rows.pads[static_cast<size_t>(selected)];
	if (direction == 0) {
		(void)Controller::PadAssign(pad.id, 0);
		return;
	}
	const int keyboard = Controller::KeyboardPlayerSetting() - 1;
	int player = pad.player < 0 && direction < 0 ? 0 : pad.player;
	do {
		player = (player + direction + Config::MAX_PLAYERS) % Config::MAX_PLAYERS;
	} while (player == keyboard);
	(void)Controller::PadAssign(pad.id, player);
}

int ItemCount(const MenuState& state) {
    if (state.page == Page::Graphics) {
        const auto snap = Loader::GraphicsSettings::Snapshot();
        if (!snap.supported) return 1; // Back only
        const auto filtered = FilteredGraphicsIndices(snap, state.gfx_cat);
        // Row 0 = Category selector, Rows 1..N = settings, followed by 5 action rows (Apply, Save, Restore, Recover, Back)
        return 1 + static_cast<int>(filtered.size()) + 5;
    }
    if (state.page == Page::Upscaling) {
        if (!NativeUpscaler::TitleSupported()) return 1; // Back only
        return LiveFgResRowVisible() ? static_cast<int>(UpItemCount) : static_cast<int>(UpItemFrameGenRes) + 1;
    }
    if (state.page == Page::Cheats) {
        return static_cast<int>(Loader::GamePatch::ListCheats().size()) + 1; // Back
    }
    if (state.page == Page::Trainer) return state.gfx_cat<0 ? KK::category_count+1 : KK::cats[std::clamp(state.gfx_cat,0,KK::category_count-1)].count+1;
    if (state.page == Page::Controllers) return ReadControllerRows().count + 2;
    return state.page == Page::ConfirmExit ? static_cast<int>(ConfirmItemCount) :
                                             static_cast<int>(MainItemCount) - (TrainerAvailable() ? 0 : 1);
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
		case 2: return "Compact";
		case 3: return "Detailed";
		case 4: return "Machine";
		default: return "Off";
	}
}

void StepMonitoring(int step) {
	SetPerformanceOverlayMode((PerformanceOverlayMode() + step + 5) % 5);
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

// The run script passes KYTY_MENU_SETTINGS (~/.config/KytyPS5-Beta/profiles/<game>.menu.json): only the
// specific setting actually changed on the Upscaling page is written there so toggling frame generation
// never pins an unintended upscaler override (e.g. "game" during startup/auto verification).
void SaveMenuChoice(bool write_upscaler, bool write_framegen, int pending_up = -1, int pending_fg = -1) {
	const char* path = std::getenv("KYTY_MENU_SETTINGS");
	if (path == nullptr || path[0] == '\0' || (!write_upscaler && !write_framegen)) {
		return;
	}
	using namespace NativeUpscaler;
	static const char* const kUpscaler[] = {"game", "hlx_fsr4", "hlx_dlss_e", "hlx_fsr4_full"}; // (by UpscalerKind value)
	static_assert(std::size(kUpscaler) == static_cast<size_t>(UpscalerKind::Count));

	std::string existing;
	if (FILE* rf = std::fopen(path, "r")) {
		char buf[512];
		const size_t n = std::fread(buf, 1, sizeof(buf) - 1, rf);
		buf[n] = '\0';
		existing.assign(buf, n);
		std::fclose(rf);
	}
	auto read_key = [&](const char* key) -> std::string {
		const std::string pat = std::string("\"") + key + "\":\"";
		const size_t pos = existing.find(pat);
		if (pos == std::string::npos) return {};
		const size_t start = pos + pat.size();
		const size_t end = existing.find('"', start);
		return end == std::string::npos ? std::string {} : existing.substr(start, end - start);
	};

	std::string up = write_upscaler ? kUpscaler[pending_up >= 0 ? pending_up : static_cast<int>(CurrentSettings().upscaler)] : read_key("upscaler");
	const auto  fg = pending_fg >= 0 ? static_cast<FrameGenMode>(pending_fg) : FrameGen();
	std::string fg_str = write_framegen
	                         ? (fg == FrameGenMode::Off ? "off" : fg == FrameGenMode::Fsr3Dynamic ? "fsr3_dynamic" : fg == FrameGenMode::Mako ? "mako"
	                            : fg == FrameGenMode::MakoDynamic ? "mako_dynamic" : fg == FrameGenMode::Lsfg ? "lsfg" : "fsr3")
	                         : read_key("framegen");

	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
	const std::string tmp = std::string(path) + ".new";
	if (FILE* f = std::fopen(tmp.c_str(), "w")) {
		std::string json = "{";
		if (!up.empty()) {
			json += "\"upscaler\":\"" + up + "\"";
		}
		if (!fg_str.empty()) {
			if (json.size() > 1) json += ",";
			json += "\"framegen\":\"" + fg_str + "\"";
		}
		json += "}\n";
		std::fwrite(json.data(), 1, json.size(), f);
		if (std::fclose(f) == 0) {
			std::rename(tmp.c_str(), path);
		}
	}
}

// Verified live changes last for this session. Other choices use the
// per-title menu sidecar and apply at the next launch.
int g_pending_upscaler = -1;
int g_pending_framegen = -1;
// The Upscaler row's order: Game -> HLX FSR 4 -> HLX FSR 4 Full -> HLX DLSS (Model E) -> ...; one whose files are not
// on this PC (HLX FSR 4 Full from a HelixSR release or import without it) is skipped, and so is one the live switch
// does not take (HLX FSR 4 Full) when the step is a live one. Game always is, so the loop ends.
NativeUpscaler::UpscalerKind NextUpscaler(int from, int step, bool live) {
    using namespace NativeUpscaler;
    static constexpr UpscalerKind kOrder[] = {UpscalerKind::Game, UpscalerKind::Hlx, UpscalerKind::HlxFull, UpscalerKind::HlxDlss};
    static_assert(std::size(kOrder) == static_cast<size_t>(UpscalerKind::Count));
    const int n = static_cast<int>(std::size(kOrder));
    int i = 0;
    while (i < n && static_cast<int>(kOrder[i]) != from) i++;
    i %= n;
    do {
        i = (i + (step < 0 ? n - 1 : 1)) % n;
    } while (!UpscalerAvailable(kOrder[i]) || (live && !LiveUpscalerTarget(kOrder[i])));
    return kOrder[i];
}
void StepUpscaling(int item, int step) {
    using namespace NativeUpscaler;
    if (auto view = PssrLive::Status(); view.enabled) {
        if (!view.ready) return;
        auto next = view.choice;
        if (item == UpItemRender) {
            constexpr uint32_t heights[] = {1080, 1296, 1440};
            const unsigned i = next.height == 1080 ? 0 : next.height == 1296 ? 1 : 2;
            next.height = heights[(i + (step < 0 ? 2 : 1)) % 3];
        } else if (item == UpItemUpscaler) {
            next.dlss = !next.dlss;
        } else if (item == UpItemFrameGen) {
            // Cycle: Off -> Native-motion -> FSR 3 -> MAKO Flow -> MAKO Game -> MAKO Dynamic -> MAKO Program -> LSFG -> Off
            // (skipping backends whose files are not installed on this PC).
            const bool mako_model = MakoModel::Installed();
            const bool mako_host  = !MakoModel::HostPath().empty();
            const bool lsfg_ok    = Libs::Graphics::MakoFrameGen::LsfgMissing()[0] == '\0';
            struct Entry { bool fg; PssrLive::FgBackend backend; };
            std::array<Entry, 8> list {};
            int n = 0;
            list[n++] = {false, PssrLive::FgBackend::Fsr3};
            list[n++] = {true, PssrLive::FgBackend::NativeMotion}; // first: the cheapest
            list[n++] = {true, PssrLive::FgBackend::Fsr3};
            if (mako_model) {
                list[n++] = {true, PssrLive::FgBackend::MakoFlow};
                list[n++] = {true, PssrLive::FgBackend::MakoGame};
                list[n++] = {true, PssrLive::FgBackend::MakoDynamic};
            }
            if (mako_host) list[n++] = {true, PssrLive::FgBackend::MakoProgram};
            if (lsfg_ok) list[n++] = {true, PssrLive::FgBackend::Lsfg};
            int cur = 0;
            for (int i = 0; i < n; ++i) {
                if (list[i].fg == next.fg && (!next.fg || list[i].backend == next.fg_backend)) {
                    cur = i;
                    break;
                }
            }
            const auto picked = list[(cur + (step < 0 ? n - 1 : 1)) % n];
            next.fg           = picked.fg;
            next.fg_backend   = picked.backend;
            next.fg_lines     = picked.fg ? (next.fg_lines != 0 ? next.fg_lines : 1440u) : 0u;
        } else if (item == UpItemFrameGenRes) {
            if (!next.fg) return;
            next.fg_lines = next.fg_lines == FgQuality::Full(PssrLive::kOutputHeight) ? 1440u : FgQuality::Full(PssrLive::kOutputHeight);
        } else return;
        (void)PssrLive::Request(next);
        g_revision.fetch_add(1, std::memory_order_acq_rel);
        return;
    }
    if (item == UpItemRender) {
        // Session-only, like the live upscaler: only the title's supported presets, never persisted.
        if (const uint32_t next = LiveRenderNextHeight(step); next != 0) {
            if (RequestLiveRender(next)) g_revision.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
        if (LiveRenderAvailable() && LiveSwitchPending() < 0) {
            const auto presets=LiveRenderPresets();
            const auto now=LevelSize(CurrentSettings().level);
            int at=-1;
            for (size_t i=0;i<presets.size();++i) if (LevelSize(PresetLevel(presets[i])).second==now.second) at=static_cast<int>(i);
            const int n=static_cast<int>(presets.size());
            if (n>0 && at>=0) {
                const int next=(at+(step<0?n-1:1))%n;
                if (RequestLiveRender(LevelSize(PresetLevel(presets[static_cast<size_t>(next)])).second))
                    g_revision.fetch_add(1,std::memory_order_acq_rel);
            }
        }
        return;
    }
    if (item == UpItemUpscaler && (LiveSwitchAvailable() || LiveSwitchPending() >= 0)) {
        // Session-only: never persist an unverified experiment as a startup default.
        if (LiveSwitchPending() < 0) {
            const auto next=NextUpscaler(static_cast<int>(CurrentSettings().upscaler),step,true);
            if (RequestLiveUpscaler(next)) {
                g_pending_upscaler=-1;
                g_revision.fetch_add(1,std::memory_order_acq_rel);
            }
        }
        return;
    }
    if ((item == UpItemFrameGen || item == UpItemFrameGenRes) && !FrameGenOutputSupported()) return;
    if ((item == UpItemFrameGen || item == UpItemFrameGenRes) && LiveFrameGenSession()) {
        // Session-only live FG backend (all GTA VI options) + live FG resolution (1440p / 2160p or 1080p / 1440p).
        if (LiveFrameGenAvailable()) {
            const uint32_t out_h   = FgLiveOutputHeight();
            const uint32_t cur_h   = FgLiveQualityLines();
            const bool     cur_on  = cur_h != 0;
            const auto     cur_be  = static_cast<PssrLive::FgBackend>(FgLiveBackend());
            if (item == UpItemFrameGen) {
                const bool mako_model = MakoModel::Installed();
                const bool mako_host  = !MakoModel::HostPath().empty();
                const bool lsfg_ok    = Libs::Graphics::MakoFrameGen::LsfgMissing()[0] == '\0';
                struct Entry { bool fg; PssrLive::FgBackend backend; };
                std::array<Entry, 8> list {};
                int n = 0;
                list[n++] = {false, PssrLive::FgBackend::Fsr3};
                list[n++] = {true, PssrLive::FgBackend::NativeMotion}; // first: the cheapest
                list[n++] = {true, PssrLive::FgBackend::Fsr3};
                if (mako_model) {
                    list[n++] = {true, PssrLive::FgBackend::MakoFlow};
                    list[n++] = {true, PssrLive::FgBackend::MakoGame};
                    list[n++] = {true, PssrLive::FgBackend::MakoDynamic};
                }
                if (mako_host) list[n++] = {true, PssrLive::FgBackend::MakoProgram};
                if (lsfg_ok) list[n++] = {true, PssrLive::FgBackend::Lsfg};
                int cur = 0;
                for (int i = 0; i < n; ++i) {
                    if (list[i].fg == cur_on && (!cur_on || list[i].backend == cur_be)) {
                        cur = i;
                        break;
                    }
                }
                const auto picked = list[(cur + (step < 0 ? n - 1 : 1)) % n];
                const uint32_t def_h = FgQuality::Valid(out_h, 1440u) ? 1440u : FgQuality::Full(out_h);
                const uint32_t want_h = picked.fg ? (cur_h != 0 ? cur_h : def_h) : 0u;
                if (RequestLiveFrameGenChoice(picked.fg, static_cast<uint8_t>(picked.backend), want_h)) g_pending_framegen = -1;
            } else if (cur_on) {
                const auto opts = FgQuality::Allowed(out_h);
                if (opts.count > 1) {
                    const uint32_t want_h = cur_h == opts.lines[0] ? opts.lines[1] : opts.lines[0];
                    if (RequestLiveFrameGenChoice(true, static_cast<uint8_t>(cur_be), want_h)) g_pending_framegen = -1;
                }
            }
        }
        g_revision.fetch_add(1, std::memory_order_acq_rel);
        return;
    }
    const auto* path = std::getenv("KYTY_MENU_SETTINGS");
    if (!path || !*path) return;
    if (item == UpItemFrameGen) {
        // Next start: Off -> FSR 3 -> MAKO FG (2x) -> MAKO FG (dynamic 60) -> LSFG (2x, where libkyty-lsfg.so and a
        // Lossless.dll are on this PC) -> Off. MAKO FG needs its model (the Decky plugin's Setup tab, or
        // kytyps5_mako.py); which MAKO runs is KYTY_MAKO_FG_VARIANT (flow, game or program).
        FrameGenMode cycle[] = {FrameGenMode::Off, FrameGenMode::Fsr3, FrameGenMode::Mako, FrameGenMode::MakoDynamic, FrameGenMode::Lsfg};
        const int    n       = Libs::Graphics::MakoFrameGen::LsfgMissing()[0] == '\0' ? 5 : 4;
        const int    old     = g_pending_framegen >= 0 ? g_pending_framegen : static_cast<int>(FrameGen());
        int          at      = 0;
        for (int i = 0; i < n; i++) {
            if (static_cast<int>(cycle[i]) == old) at = i;
        }
        g_pending_framegen = static_cast<int>(cycle[(at + (step < 0 ? n - 1 : 1)) % n]);
        SaveMenuChoice(false, true, -1, g_pending_framegen);
    } else if (item == UpItemUpscaler) {
        const int old = g_pending_upscaler >= 0 ? g_pending_upscaler : static_cast<int>(CurrentSettings().upscaler);
        g_pending_upscaler = static_cast<int>(NextUpscaler(old, step, false));
        SaveMenuChoice(true, false, g_pending_upscaler, -1);
    }
    g_revision.fetch_add(1, std::memory_order_acq_rel);
}

void LeaveGame() {
	SDL_Event quit {};
	quit.type = SDL_EVENT_QUIT;
	SDL_PushEvent(&quit);
}

void Activate(const MenuState& state) {
	if (state.page == Page::Main) {
		switch (state.selected) {
			case ItemResume: SetState({}); break;
			case ItemMonitoring: StepMonitoring(1); break;
			case ItemGraphics:
				Loader::GraphicsSettings::RefreshReadbackNow();
				SetState({Page::Graphics, 0, 0});
				break;
			case ItemUpscaling: SetState({Page::Upscaling, 0, 0}); break;
            case ItemCheats:
                SetCheatMessage("");
                SetState({Page::Cheats, 0, 0});
                break;
			case ItemControllers: SetState({Page::Controllers, 0}); break;
			case ItemExit: SetState({Page::ConfirmExit, ConfirmExitGame, 0}); break;
            case ItemTrainer:
                if(TrainerAvailable())SetState({Page::Trainer,0,-1});
                break;
			default: break;
		}
		return;
	}
    if(state.page==Page::Trainer){
        if(!TrainerAvailable()){SetState({});return;}
        if(state.gfx_cat<0){
            if(state.selected>=0&&state.selected<KK::category_count){
                // First row always samples the category without a mutation.
                Loader::KeroseneProbe::Submit(KK::cats[state.selected].rows[0].id);
                SetState({Page::Trainer,0,state.selected});
                return;
            }
            SetState({Page::Main,ItemTrainer,0});return;
        }
        const int cat=std::clamp(state.gfx_cat,0,KK::category_count-1);
        const auto& c=KK::cats[cat];
        if(state.selected>=c.count){SetState({Page::Trainer,cat,-1});return;}
        if(TrainerAvailable()&&state.selected>=0){
            const int id = c.rows[state.selected].id;
            (void)Loader::KeroseneProbe::Submit(id == KK::SpawnBase ? id + g_vehicle_model.load() : id);
            g_revision.fetch_add(1,std::memory_order_acq_rel);
        }
        return;
    }
    if (state.page == Page::Controllers) {
        ActivateControllerRow(state.selected, 0);
        return;
    }
    if (state.page == Page::Graphics) {
        const auto snap = Loader::GraphicsSettings::Snapshot();
        if (!snap.supported) {
            SetState({Page::Main, ItemGraphics, 0});
            return;
        }
        const auto filtered = FilteredGraphicsIndices(snap, state.gfx_cat);
        const int  n_set    = static_cast<int>(filtered.size());
        if (state.selected == 0) {
            const int n_cat = static_cast<int>(snap.categories.size()) + 1;
            SetState({Page::Graphics, 0, (state.gfx_cat + 1) % n_cat});
        } else if (state.selected >= 1 && state.selected <= n_set) {
            const auto& st = snap.settings[filtered[static_cast<size_t>(state.selected - 1)]];
            Loader::GraphicsSettings::StageStep(st.id, 1);
            g_revision.fetch_add(1, std::memory_order_acq_rel);
        } else {
            const int action = state.selected - (1 + n_set);
            std::string msg;
            switch (action) {
                case 0: Loader::GraphicsSettings::ApplyStaged(&msg); break;
                case 1: Loader::GraphicsSettings::SaveCustomConfig(&msg); break;
                case 2: Loader::GraphicsSettings::RestoreOriginal(&msg); break;
                case 3: Loader::GraphicsSettings::RecoverLastWorking(&msg); break;
                default: SetState({Page::Main, ItemGraphics, 0}); return;
            }
            g_revision.fetch_add(1, std::memory_order_acq_rel);
        }
        return;
    }
    if (state.page == Page::Upscaling) {
        if (!NativeUpscaler::TitleSupported() || state.selected == UpscalingBackItem()) {
            SetState({Page::Main, ItemUpscaling, 0});
        } else {
            StepUpscaling(state.selected, 1);
        }
        return;
    }
    if (state.page == Page::Cheats) {
        const auto cheats = Loader::GamePatch::ListCheats();
        if (state.selected < static_cast<int>(cheats.size())) {
            const auto result = Loader::GamePatch::ToggleCheat(static_cast<size_t>(state.selected));
            SetCheatMessage(result.message);
        } else {
            SetState({Page::Main, ItemCheats, 0});
        }
        return;
    }
	if (state.selected == ConfirmExitGame) {
		SetState({});
        MarkUserExit();
        LeaveGame();
	} else {
		SetState({Page::Main, ItemExit, 0});
	}
}

void Back(const MenuState& state) {
    if(state.page==Page::Trainer){SetState(state.gfx_cat<0?MenuState{Page::Main,ItemTrainer,0}:MenuState{Page::Trainer,state.gfx_cat,-1});return;}
    if (state.page == Page::Controllers) {
        SetState({Page::Main, ItemControllers});
        return;
    }
    if (state.page == Page::Graphics) {
        SetState({Page::Main, ItemGraphics, 0});
        return;
    }
    if (state.page == Page::Upscaling) {
        SetState({Page::Main, ItemUpscaling, 0});
        return;
    }
    if (state.page == Page::Cheats) {
        SetState({Page::Main, ItemCheats, 0});
    } else {
	    SetState(state.page == Page::ConfirmExit ? MenuState {Page::Main, ItemExit, 0} : MenuState {});
    }
}

// Navigation shared by the gamepad and the keyboard. True when the menu took the input.
bool Navigate(int up_down, int left_right, bool accept, bool back) {
	MenuState state = GetState();
	if (state.page == Page::Closed) {
		return false;
	}
	if (up_down != 0) {
		const int count = ItemCount(state);
		state.selected  = (std::min(state.selected, count - 1) + up_down + count) % count;
		SetState(state);
    } else if(left_right!=0 && PickingVehicle(state)){
        StepVehicle(left_right,false);
    } else if(left_right!=0&&state.page==Page::Trainer){
        const int count=ItemCount(state);
        state.selected=std::clamp(state.selected+left_right*5,0,count-1);
        SetState(state);
	} else if (left_right != 0 && state.page == Page::Main && state.selected == ItemMonitoring) {
		StepMonitoring(left_right);
	} else if (left_right != 0 && state.page == Page::Graphics) {
		const auto snap = Loader::GraphicsSettings::Snapshot();
		if (snap.supported) {
			const auto filtered = FilteredGraphicsIndices(snap, state.gfx_cat);
			const int  n_set    = static_cast<int>(filtered.size());
			if (state.selected == 0) {
				const int n_cat = static_cast<int>(snap.categories.size()) + 1;
				state.gfx_cat   = (state.gfx_cat + left_right + n_cat) % n_cat;
				SetState(state);
			} else if (state.selected >= 1 && state.selected <= n_set) {
				const auto& st = snap.settings[filtered[static_cast<size_t>(state.selected - 1)]];
				Loader::GraphicsSettings::StageStep(st.id, left_right);
				g_revision.fetch_add(1, std::memory_order_acq_rel);
			}
		}
	} else if (left_right != 0 && state.page == Page::Upscaling && NativeUpscaler::TitleSupported()) {
		StepUpscaling(state.selected, left_right);
	} else if (left_right != 0 && state.page == Page::Controllers) {
		ActivateControllerRow(state.selected, left_right);
	} else if (accept) {
		Activate(state);
	} else if (back) {
		Back(state);
	}
	return true;
}

} // namespace

bool ProcessGameMenuInput(const SDL_Event& event) {
	if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
		const bool down   = event.gbutton.down;
		const auto button = static_cast<SDL_GamepadButton>(event.gbutton.button);
		if (button == SDL_GAMEPAD_BUTTON_BACK) {
			g_back_down = down;
		} else if (button == SDL_GAMEPAD_BUTTON_START) {
			g_start_down = down;
		}
		if (!down) {
			return false; // releases go on to the game: nothing stays held there
		}
		const bool combination = (button == SDL_GAMEPAD_BUTTON_BACK && g_start_down) ||
		                         (button == SDL_GAMEPAD_BUTTON_START && g_back_down);
		if (button == SDL_GAMEPAD_BUTTON_GUIDE || combination) {
			SetState(GameMenuOpen() ? MenuState {} : MenuState {Page::Main, ItemResume});
			return true;
		}
		switch (button) {
			case SDL_GAMEPAD_BUTTON_DPAD_UP: return Navigate(-1, 0, false, false);
			case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return Navigate(1, 0, false, false);
			case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return Navigate(0, -1, false, false);
			case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return Navigate(0, 1, false, false);
			case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:
			case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: {
				MenuState st = GetState();
                if (PickingVehicle(st)) {
                    StepVehicle(button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER ? -1 : 1, true);
                    return true;
                }
                if (st.page == Page::Graphics) {
					const auto snap = Loader::GraphicsSettings::Snapshot();
					if (snap.supported) {
						const int n_cat = static_cast<int>(snap.categories.size()) + 1;
						const int dir   = button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER ? 1 : -1;
						st.gfx_cat      = (st.gfx_cat + dir + n_cat) % n_cat;
						st.selected     = 0;
						SetState(st);
					}
					return true;
				}
				return GameMenuOpen();
			}
			case SDL_GAMEPAD_BUTTON_SOUTH: return Navigate(0, 0, true, false);
			case SDL_GAMEPAD_BUTTON_EAST: return Navigate(0, 0, false, true);
			default: return GameMenuOpen();
		}
	}
	if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
		return GameMenuOpen();
	}
	// A key the menu took on its way down is the menu's on its way up too: the game must not see a lone release
	// (Yotei opened its own pause menu from the Enter/arrow releases of a menu session).
	static std::array<bool, SDL_SCANCODE_COUNT> taken {};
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
			SetState(GameMenuOpen() ? MenuState {} : MenuState {Page::Main, ItemResume});
		}
		return true;
	}
	if (event.type == SDL_EVENT_KEY_DOWN && GameMenuOpen()) {
		if ((event.key.key == SDLK_PAGEUP || event.key.key == SDLK_PAGEDOWN) && PickingVehicle(GetState())) {
            StepVehicle(event.key.key == SDLK_PAGEUP ? -1 : 1, true);
            return true;
        }
        switch (event.key.key) {
			case SDLK_UP: return Navigate(-1, 0, false, false);
			case SDLK_DOWN: return Navigate(1, 0, false, false);
			case SDLK_LEFT: return Navigate(0, -1, false, false);
			case SDLK_RIGHT: return Navigate(0, 1, false, false);
			case SDLK_RETURN:
			case SDLK_KP_ENTER: return Navigate(0, 0, true, false);
			case SDLK_ESCAPE:
			case SDLK_BACKSPACE: return Navigate(0, 0, false, true);
			default: return true;
		}
	}
	return false;
}

bool GameMenuOpen() noexcept {
	return g_open.load(std::memory_order_acquire);
}

uint64_t GameMenuRevision() noexcept {
	return g_revision.load(std::memory_order_acquire) + Controller::PadRouterRevision() + (GameMenuOpen() ? static_cast<uint64_t>(Loader::KeroseneProbe::Status()) * 32 : 0);
}

void DrawGameMenu(vk::Extent2D extent) {
	const MenuState state = GetState();
	if (state.page == Page::Closed) {
		return;
	}
	const ImVec2 display(static_cast<float>(extent.width), static_cast<float>(extent.height));
	const float  scale = std::max(std::min(display.x / 1280.0f, display.y / 720.0f), 0.5f);
	// No full-screen dark backdrop so the live game remains clearly visible while adjusting settings.
	if (state.page == Page::Graphics) {
		ImGui::SetNextWindowPos({28.0f * scale, display.y * 0.5f}, ImGuiCond_Always, {0.0f, 0.5f});
	} else {
		ImGui::SetNextWindowPos({display.x * 0.5f, display.y * 0.5f}, ImGuiCond_Always, {0.5f, 0.5f});
	}
    constexpr const char* hint = "Cross / Enter: select    Circle / Esc: back    PS / F10: close";
    ImGui::PushFont(nullptr, 17.0f * scale);
    const float hint_width = ImGui::CalcTextSize(hint).x + 2.0f * 24.0f * scale;
    ImGui::PopFont();
    const float desired_w = state.page == Page::Graphics ? 700.0f * scale : 500.0f * scale;
    ImGui::SetNextWindowSize(
        {std::max(std::min(std::max(desired_w, hint_width), display.x - 56.0f * scale), 1.0f), 0.0f},
        ImGuiCond_Always);
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.06f, 0.08f, 0.12f, 0.86f));
	ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.45f, 0.62f, 0.85f, 0.45f));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f * scale);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {24.0f * scale, 22.0f * scale});
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {12.0f * scale, 12.0f * scale});
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * scale);
	ImGui::PushFont(nullptr, 22.0f * scale);
	constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
	                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
	                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
	ImGui::Begin("##KytyGameMenu", nullptr, flags);
	ImGui::TextUnformatted("KytyPS5-Native");
	ImGui::SameLine();
	ImGui::TextDisabled("%s", NativeGpu::PrimaryRendering() ? "native PS5 GPU path" : "Vulkan path");
	ImGui::Separator();
	float       row_height = 44.0f * scale; // the patch list uses smaller rows
	auto        row        = [&](int index, const char* label, const char* value) {
        const bool selected = state.selected == index;
        const ImVec2 start  = ImGui::GetCursorScreenPos();
        const float  width  = ImGui::GetContentRegionAvail().x;
        if (selected) {
            ImGui::GetWindowDrawList()->AddRectFilled(start, {start.x + width, start.y + row_height},
                                                      IM_COL32(255, 255, 255, 40), 6.0f * scale);
        }
        // Independent, clipped columns prevent long names and values from painting over
        // each other. Fit text down to a readable floor, then ellipsize at UTF-8 boundaries.
        const float pad = 12.0f * scale;
        const float gap = 12.0f * scale;
        const float inner = std::max(1.0f, width - 2.0f * pad);
        const float left_w = value ? std::max(1.0f, (inner - gap) * 0.52f) : inner;
        const float right_w = std::max(1.0f, inner - left_w - gap);
        auto draw_cell = [&](const char* text, float x, float cell_w, bool right, ImU32 color) {
            if (!text || cell_w <= 1.0f) return;
            std::string fitted(text);
            const float size = ImGui::GetFontSize();
            const float measured = ImGui::CalcTextSize(fitted.c_str()).x;
            const float floor = std::min(size, 15.0f * scale);
            const float font_size = std::clamp(size * cell_w / std::max(1.0f, measured), floor, size);
            ImGui::PushFont(nullptr, font_size);
            if (ImGui::CalcTextSize(fitted.c_str()).x > cell_w) {
                while (!fitted.empty() && ImGui::CalcTextSize((fitted + "...").c_str()).x > cell_w) {
                    size_t cut = fitted.size() - 1;
                    while (cut > 0 && (static_cast<unsigned char>(fitted[cut]) & 0xc0u) == 0x80u) --cut;
                    fitted.resize(cut);
                }
                fitted += "...";
            }
            const float text_w = ImGui::CalcTextSize(fitted.c_str()).x;
            const float y = start.y + (row_height - ImGui::GetTextLineHeight()) * 0.5f;
            auto* draw = ImGui::GetWindowDrawList();
            draw->PushClipRect({x, start.y}, {x + cell_w, start.y + row_height}, true);
            draw->AddText({right ? x + std::max(0.0f, cell_w - text_w) : x, y}, color, fitted.c_str());
            draw->PopClipRect();
            ImGui::PopFont();
        };
        draw_cell(label, start.x + pad, left_w, false, IM_COL32(240, 240, 245, 255));
        if (value) draw_cell(value, start.x + pad + left_w + gap, right_w, true, IM_COL32(170, 200, 255, 255));
        ImGui::Dummy({width, row_height});
	};
	if (state.page == Page::Main) {
		const auto gfx_snap = Loader::GraphicsSettings::Snapshot();
		row(ItemResume, "Resume", nullptr);
		row(ItemMonitoring, "Monitoring", MonitoringLabel(PerformanceOverlayMode()));
		row(ItemGraphics, "Graphics Settings",
		    gfx_snap.supported ? (gfx_snap.any_pending_restart ? "RESTART PENDING" : gfx_snap.game_name.c_str())
		                       : "n/a");
		row(ItemUpscaling, "Upscaling", NativeUpscaler::TitleSupported()
		                                    ? NativeUpscaler::UpscalerName(NativeUpscaler::CurrentSettings().upscaler)
		                                    : "n/a");
        row(ItemCheats, "Cheats / Patches", nullptr);
        const auto pads = std::to_string(Controller::PadList(nullptr, 0));
        row(ItemControllers, "Controllers", pads.c_str());
		row(ItemExit, "Exit game", nullptr);
        if (TrainerAvailable()) {
            row(ItemTrainer,"Story trainer","Offline");
        }
    } else if(state.page==Page::Trainer){
        namespace Trainer = Loader::KeroseneProbe;
        const bool root=state.gfx_cat<0;
        const auto& c=KK::cats[std::clamp(state.gfx_cat,0,KK::category_count-1)];
        const int status=Trainer::Status();
        ImGui::TextUnformatted(root?"Story trainer":c.name);
        ImGui::PushFont(nullptr,16.0f*scale);
        const int lastId=Trainer::State(0);
        const auto* last=KK::Find(lastId);
        const bool phone = !root && state.selected>=0 && state.selected<c.count &&
            c.rows[state.selected].id==KK::GiveWeapons;
        const int result=Trainer::Result();
        if(root)ImGui::TextUnformatted("Offline only. Changes can affect story progress.");
        else if(!TrainerAvailable())ImGui::TextUnformatted("Unavailable outside offline mode");
        else if(status==KK::streaming)ImGui::TextUnformatted("Streaming vehicle...");
        else if(status==KK::playing)ImGui::TextUnformatted("Sending phone code. Leave pad idle.");
        else if(result==-5||result==-6||result==-8)ImGui::TextUnformatted(KK::Result(result));
        else ImGui::TextWrapped("%s - %s",KK::ModelAction(lastId)?KK::models[lastId-KK::SpawnBase].name:last?last->label:"Trainer",
            status==1?KK::Result(result):"Waiting for script");
        if (PickingVehicle(state)) ImGui::TextWrapped("%s - Left/Right model, L1/R1 group, Cross spawn",
                                                      KK::models[g_vehicle_model.load()].group);
        else if(phone) ImGui::TextWrapped("Open phone first. Cross sends L1+R1 with R U L U R U L U U.");
        else ImGui::TextDisabled(root?"Cross opens a category":"Last reading shown. First row refreshes.");
        ImGui::PopFont();
        row_height=32.0f*scale;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{12.0f*scale,4.0f*scale});
        ImGui::PushFont(nullptr,19.0f*scale);
        const int total=root?KK::category_count+1:c.count+1;
        const int fit=std::max(3,static_cast<int>((display.y*0.91f-340.0f*scale)/(row_height+4.0f*scale)));
        const int shown=std::min(total,fit);
        const int first=std::clamp(state.selected-shown+1,0,std::max(0,total-shown));
        ImGui::TextDisabled("%d-%d of %d",first+1,first+shown,total);
        for(int i=first;i<first+shown;++i){
            if(root){
                if(i<KK::category_count){const auto n=std::to_string(KK::cats[i].count);row(i,KK::cats[i].name,n.c_str());}
                else row(i,"Back",nullptr);
            }else if(i<c.count){
                const int id=c.rows[i].id;
                const int value=Trainer::State(id);
                char label[32]{};
                if(value==-8)std::snprintf(label,sizeof label,"Needs Wheel + Trunk v0.8");
                else if(value==-2)std::snprintf(label,sizeof label,"Patch conflict");
                else if(id==KK::SpawnBase)std::snprintf(label,sizeof label,"< %s >", KK::models[g_vehicle_model.load()].name);
                else if(id==KK::GiveWeapons)std::snprintf(label,sizeof label,"Phone code");
                else if(KK::Toggle(id))std::snprintf(label,sizeof label,"%s",value<0?"Unknown":value?"ON":"OFF");
                else if(value>=0&&id==KK::ReadTime)std::snprintf(label,sizeof label,"%02d:%02d",value/60,value%60);
                else if(value>=0&&id==KK::FuelStatus)std::snprintf(label,sizeof label,"%d%%",value);
                else if(value>=0)std::snprintf(label,sizeof label,"%d",value);
                else if(i==0)std::snprintf(label,sizeof label,"Refresh");
                row(i,c.rows[i].label,*label?label:nullptr);
            }
            else row(i,"Back to categories",nullptr);
        }
        ImGui::PopFont();
        ImGui::PopStyleVar();
    } else if (state.page == Page::Graphics) {
        using namespace Loader::GraphicsSettings;
        const auto snap = Snapshot();
        if (!snap.supported) {
            ImGui::TextUnformatted("Graphics Settings");
            ImGui::PushFont(nullptr, 16.0f * scale);
            ImGui::TextWrapped("%s", snap.status_message.c_str());
            ImGui::PopFont();
            row(0, "Back", nullptr);
        } else {
            ImGui::TextWrapped("%s — Graphics", snap.game_name.c_str());
            ImGui::PushFont(nullptr, 15.0f * scale);
            ImGui::TextDisabled("%s  %s", snap.title_id.c_str(), snap.version.c_str());
            ImGui::PopFont();
            if (snap.any_pending_restart) {
                ImGui::PushFont(nullptr, 16.0f * scale);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.28f, 1.0f));
                ImGui::TextWrapped("PENDING RESTART: Save & restart the game for startup-only graphics changes to take effect.");
                ImGui::PopStyleColor();
                ImGui::PopFont();
            }
            const auto filtered = FilteredGraphicsIndices(snap, state.gfx_cat);
            const int  n_set    = static_cast<int>(filtered.size());
            const int  total    = 1 + n_set + 5;
            row_height          = 34.0f * scale;
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {12.0f * scale, 4.0f * scale});
            ImGui::PushFont(nullptr, 18.0f * scale);
            const float spacing = 4.0f * scale;
            const float fixed   = 450.0f * scale;
            const int   fit     = std::max(4, static_cast<int>((display.y * 0.92f - fixed) / (row_height + spacing)));
            const int   shown   = std::min(total, fit);
            static int  gfx_first = 0;
            if (state.selected < gfx_first) gfx_first = state.selected;
            if (state.selected >= gfx_first + shown) gfx_first = state.selected - shown + 1;
            gfx_first = std::clamp(gfx_first, 0, std::max(0, total - shown));

            ImGui::PushFont(nullptr, 15.0f * scale);
            if (gfx_first > 0) ImGui::TextDisabled("^ %d more above", gfx_first);
            ImGui::PopFont();

            const float list_top = ImGui::GetCursorScreenPos().y;
            for (int idx = gfx_first; idx < gfx_first + shown; ++idx) {
                if (idx == 0) {
                    const std::string cat_label = (state.gfx_cat > 0 && state.gfx_cat <= static_cast<int>(snap.categories.size()))
                                                      ? snap.categories[static_cast<size_t>(state.gfx_cat - 1)]
                                                      : std::string("All Categories");
                    const std::string val = "< " + cat_label + " >  (L1/R1)";
                    row(idx, "Category", val.c_str());
                } else if (idx >= 1 && idx <= n_set) {
                    const auto& st = snap.settings[filtered[static_cast<size_t>(idx - 1)]];
                    const bool staged_diff = (st.staged_has_override != st.has_override) ||
                                             (st.staged_has_override && st.formatted_staged != st.formatted_desired);
                    std::string val;
                    if (st.conflict) {
                        val = "CONFLICT";
                    } else {
                        val = "< " + st.formatted_staged + (staged_diff ? "*" : "") + " >";
                        if (st.overwritten_by_game) val += "  !";
                        else if (st.pending_restart) val += "  RESTART*";
                        else if (st.apply_mode == ApplyMode::Live) val += "  LIVE";
                        else if (st.apply_mode == ApplyMode::ReloadRequired) val += "  RELOAD";
                        else val += "  RESTART";
                    }
                    row(idx, st.label.c_str(), val.c_str());
                } else {
                    const int act = idx - (1 + n_set);
                    switch (act) {
                        case 0: row(idx, "Apply Changes", snap.has_staged_changes ? "PENDING" : "Up to date"); break;
                        case 1: row(idx, "Save Custom Configuration", "Shared w/ Launcher"); break;
                        case 2: row(idx, "Restore Defaults", snap.any_overrides ? "Restore Originals" : "Original Defaults"); break;
                        case 3: row(idx, "Recover Last Known Working", snap.has_last_working ? "Available" : "None yet"); break;
                        default: row(idx, "Back", nullptr); break;
                    }
                }
            }
            const float list_bottom = ImGui::GetCursorScreenPos().y - spacing;
            if (shown < total) {
                const float x     = ImGui::GetWindowPos().x + ImGui::GetWindowSize().x - 12.0f * scale;
                const float track = list_bottom - list_top;
                const float thumb = std::max(track * static_cast<float>(shown) / static_cast<float>(total), 12.0f * scale);
                const float y     = list_top + (track - thumb) * static_cast<float>(gfx_first) / static_cast<float>(total - shown);
                auto*       draw  = ImGui::GetWindowDrawList();
                draw->AddRectFilled({x - 2.0f * scale, list_top}, {x + 2.0f * scale, list_bottom}, IM_COL32(255, 255, 255, 30), 2.0f * scale);
                draw->AddRectFilled({x - 3.0f * scale, y}, {x + 3.0f * scale, y + thumb}, IM_COL32(170, 200, 255, 200), 3.0f * scale);
            }
            ImGui::PushFont(nullptr, 15.0f * scale);
            if (gfx_first + shown < total) ImGui::TextDisabled("v %d more below", total - gfx_first - shown);
            ImGui::PopFont();
            ImGui::PopFont();
            ImGui::PopStyleVar();
            ImGui::Separator();
            ImGui::PushFont(nullptr, 15.5f * scale);
            if (state.selected >= 1 && state.selected <= n_set) {
                const auto& st = snap.settings[filtered[static_cast<size_t>(state.selected - 1)]];
                ImGui::TextWrapped("%s", st.label.c_str());
                std::string detail = "Selected: " + st.formatted_staged;
                if (st.original_known) detail += "  |  Original: " + st.formatted_original + " (Default)";
                if (st.effective_known) detail += "  |  Effective: " + st.formatted_effective;
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.76f, 0.88f, 1.0f, 1.0f));
                ImGui::TextWrapped("%s", detail.c_str());
                ImGui::PopStyleColor();
                ImGui::TextWrapped("%s", st.description.c_str());
                // Display full options with (Default) appended to the verified original option,
                // or a visual slider bar with a labeled original tick for sliders.
                if (st.kind == ControlKind::Toggle || st.kind == ControlKind::Selector) {
                    std::string opts = "Options: ";
                    const int n_opt = st.kind == ControlKind::Toggle ? 2 : static_cast<int>(st.choices.size());
                    const int cur_i = st.staged_has_override ? static_cast<int>(std::llround(st.staged_value))
                                    : st.original_known      ? static_cast<int>(std::llround(st.original_value))
                                    : st.effective_known     ? static_cast<int>(std::llround(st.effective_value))
                                                             : -1;
                    const int def_i = st.original_known ? static_cast<int>(std::llround(st.original_value)) : -1;
                    for (int oi = 0; oi < n_opt; ++oi) {
                        if (oi > 0) opts += "  |  ";
                        std::string name = st.kind == ControlKind::Toggle
                                               ? (oi == 0 ? "Off" : "On")
                                               : st.choices[static_cast<size_t>(oi)];
                        if (oi == def_i) name += " (Default)";
                        if (oi == cur_i) opts += "[" + name + "]";
                        else opts += name;
                    }
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.76f, 0.88f, 1.0f, 1.0f));
                    ImGui::TextWrapped("%s", opts.c_str());
                    ImGui::PopStyleColor();
                } else {
                    const double span = std::max(1e-6, st.max_value - st.min_value);
                    const double cur_v = st.staged_has_override ? st.staged_value
                                       : st.original_known      ? st.original_value
                                       : st.effective_known     ? st.effective_value
                                                                : st.min_value;
                    const float cur_t = static_cast<float>(std::clamp((cur_v - st.min_value) / span, 0.0, 1.0));
                    const ImVec2 bar_pos = ImGui::GetCursorScreenPos();
                    const float  bar_w   = std::max(120.0f * scale, ImGui::GetContentRegionAvail().x - 16.0f * scale);
                    const float  bar_h   = 10.0f * scale;
                    auto* draw = ImGui::GetWindowDrawList();
                    draw->AddRectFilled(bar_pos, {bar_pos.x + bar_w, bar_pos.y + bar_h}, IM_COL32(255, 255, 255, 35), 4.0f * scale);
                    draw->AddRectFilled(bar_pos, {bar_pos.x + bar_w * cur_t, bar_pos.y + bar_h}, IM_COL32(120, 185, 255, 220), 4.0f * scale);
                    if (st.original_known) {
                        const float def_t = static_cast<float>(std::clamp((st.original_value - st.min_value) / span, 0.0, 1.0));
                        const float tx    = bar_pos.x + bar_w * def_t;
                        draw->AddLine({tx, bar_pos.y - 3.0f * scale}, {tx, bar_pos.y + bar_h + 3.0f * scale},
                                      IM_COL32(255, 215, 110, 255), 2.5f * scale);
                    }
                    ImGui::Dummy({bar_w, bar_h + 4.0f * scale});
                    char range_buf[160];
                    if (st.kind == ControlKind::IntSlider) {
                        std::snprintf(range_buf, sizeof(range_buf), "Range: %d%s .. %d%s%s%s",
                                      static_cast<int>(std::llround(st.min_value)), st.unit_suffix.c_str(),
                                      static_cast<int>(std::llround(st.max_value)), st.unit_suffix.c_str(),
                                      st.original_known ? "    |    Original tick: " : "",
                                      st.original_known ? (st.formatted_original + " (Default)").c_str() : "");
                    } else {
                        std::snprintf(range_buf, sizeof(range_buf), "Range: %.2f%s .. %.2f%s%s%s",
                                      st.min_value, st.unit_suffix.c_str(),
                                      st.max_value, st.unit_suffix.c_str(),
                                      st.original_known ? "    |    Original tick: " : "",
                                      st.original_known ? (st.formatted_original + " (Default)").c_str() : "");
                    }
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.85f, 0.50f, 1.0f));
                    ImGui::TextWrapped("%s", range_buf);
                    ImGui::PopStyleColor();
                }
                if (st.conflict) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.45f, 1.0f));
                    ImGui::TextWrapped("Conflict: %s", st.conflict_reason.c_str());
                    ImGui::PopStyleColor();
                } else if (st.overwritten_by_game) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.28f, 1.0f));
                    ImGui::TextWrapped("Warning: game overwrote this runtime value (desired %s, effective %s).",
                                       st.formatted_desired.c_str(), st.formatted_effective.c_str());
                    ImGui::PopStyleColor();
                }
            } else if (!snap.conflict_summary.empty()) {
                ImGui::TextWrapped("%s", snap.conflict_summary.c_str());
            }
            if (!snap.last_action_message.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.68f, 0.85f, 1.0f, 1.0f));
                ImGui::TextWrapped("%s", snap.last_action_message.c_str());
                ImGui::PopStyleColor();
            } else {
                ImGui::TextWrapped("Left/Right: adjust value | L1/R1: category | Apply Changes: commit");
            }
            ImGui::PopFont();
        }
    } else if (state.page == Page::Upscaling) {
        using namespace NativeUpscaler;
        ImGui::TextUnformatted("Upscaling");
        if (auto view = PssrLive::Status(); view.enabled) {
            const auto c = view.choice;
            const auto wrap = [&](const char* text) -> std::string {
                return view.ready ? (std::string("< ") + text + " >") : std::string(text);
            };
            const std::string up_lbl = wrap(c.dlss ? "HLX DLSS Model E (HDR bridge)" : "HLX FSR 4 (KHL2 exposure)");
            const std::string res_lbl = wrap(c.height == 1080 ? "Performance  1920 x 1080" :
                                             c.height == 1296 ? "Balanced  2304 x 1296" : "Quality  2560 x 1440");
            const std::string fg_lbl = wrap(!c.fg ? "Off" : PssrLive::FgBackendName(c.fg_backend));
            const std::string fgr_lbl = !c.fg ? std::string("Off")
                                              : wrap(c.fg_lines == FgQuality::Full(PssrLive::kOutputHeight)
                                                         ? "3840 x 2160 (full output)"
                                                         : "2560 x 1440");
            row(UpItemUpscaler, view.ready ? "Upscaler (live)" : "Upscaler", up_lbl.c_str());
            row(UpItemRender, view.ready ? "Render resolution (live)" : "Render resolution", res_lbl.c_str());
            row(UpItemFrameGen, view.ready ? "Frame generation (live)" : "Frame generation", fg_lbl.c_str());
            row(UpItemFrameGenRes, view.ready && c.fg ? "FG resolution (live)" : "FG resolution", fgr_lbl.c_str());
            row(UpItemBack, "Back", nullptr);
            ImGui::Separator();
            ImGui::PushFont(nullptr, 16.0f * scale);
            ImGui::TextWrapped("Session-only live PSSR -> 3840 x 2160. Pool caps presets at 1440p. FG interpolates at the chosen "
                               "output height with render-resolution guides; a quality that does not fit memory is refused.");
            ImGui::TextWrapped("%s", view.message);
            if (const std::string fg_status = FrameGenStatus(); !fg_status.empty()) {
                ImGui::TextWrapped("%s", fg_status.c_str());
            }
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("%s", view.ready ? "Left / Right: change live. Game TAA & output resolution: launcher (restart)." :
                               "Rows show the last confirmed settings. Changes wait until verified.");
            ImGui::PopStyleColor();
            ImGui::PopFont();
        } else if (!TitleSupported()) {
            ImGui::PushFont(nullptr, 16.0f * scale);
            ImGui::TextWrapped("%s", Status().c_str());
            ImGui::PopFont();
            row(0, "Back", nullptr);
        } else {
            const auto s      = CurrentSettings();
            const int  level  = s.preset == Preset::Custom ? s.level : PresetLevel(s.preset);
            const auto size   = LevelSize(level);
            const auto output = OutputSize();
            const auto target = TargetSize();
            char       ratio[160];
            const int live_pending=LiveSwitchPending();
            const bool live=LiveSwitchAvailable() || (live_pending>=0 && LiveRenderRequested()==0);
            const auto pending_up = live_pending>=0 ? static_cast<UpscalerKind>(live_pending) :
                g_pending_upscaler >= 0 ? static_cast<UpscalerKind>(g_pending_upscaler) : s.upscaler;
            const std::string up = std::string("< ") + UpscalerName(pending_up) + " >" +
                (live_pending>=0 ? " (switching)" : g_pending_upscaler>=0 ? " (restart)" : "");
            row(UpItemUpscaler, live?"Upscaler (live)":"Upscaler", up.c_str());
            {
                const uint32_t want=LiveRenderRequested();
                const bool live_render=LiveRenderAvailable() || want!=0;
                char label[96];
                std::snprintf(label,sizeof(label),"%s%u x %u%s%s",live_render?"< ":"",size.first,size.second,
                              live_render?" >":" (launcher)",want!=0?" (switching)":"");
                row(UpItemRender,live_render?"Render resolution (live)":"Render resolution",label);
            }
            const bool live_fg = LiveFrameGenSession();
            const auto fg_lines = live_fg ? FgLiveQualityLines() : 0u;
            const auto fg_out_h = live_fg ? FgLiveOutputHeight() : 0u;
            const bool can_change_fg = live_fg && LiveFrameGenAvailable();
            if (live_fg) {
                const auto cur_be = static_cast<PssrLive::FgBackend>(FgLiveBackend());
                const std::string be_name = fg_lines != 0 ? PssrLive::FgBackendName(cur_be) : "Off";
                const std::string fg = !FrameGenOutputSupported() ? "Unavailable at this output"
                    : std::string(can_change_fg ? "< " : "") + be_name + (can_change_fg ? " >" : " (wait)");
                row(UpItemFrameGen, "Frame generation (live)", fg.c_str());
                std::string fgr = "Off";
                if (fg_lines != 0) {
                    char buf[64];
                    const uint32_t w = FgQuality::Width(fg_out_h * 16u / 9u, fg_out_h, fg_lines);
                    std::snprintf(buf, sizeof(buf), "%u x %u%s", w, fg_lines,
                                  fg_lines == FgQuality::Full(fg_out_h) ? " (full output)" : "");
                    fgr = std::string(can_change_fg ? "< " : "") + buf + (can_change_fg ? " >" : "");
                }
                row(UpItemFrameGenRes, can_change_fg && fg_lines != 0 ? "FG resolution (live)" : "FG resolution", fgr.c_str());
                row(UpItemBack, "Back", nullptr);
            } else {
                const auto pending_fg = g_pending_framegen >= 0 ? static_cast<FrameGenMode>(g_pending_framegen) : FrameGen();
                const std::string fg = !FrameGenOutputSupported() ? "Unavailable at this output"
                    : std::string("< ") + FrameGenName(pending_fg) + " >" + (g_pending_framegen >= 0 ? " (restart)" : "");
                row(UpItemFrameGen, "Frame generation", fg.c_str());
                row(UpItemFrameGenRes, "Back", nullptr);
            }
            ImGui::Separator();
            ImGui::PushFont(nullptr, 16.0f * scale);
            uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
            if (CompletedCompositeSize(rw, rh, ow, oh)) {
                std::snprintf(ratio, sizeof(ratio), "%s: %u x %u -> %u x %u (%.2fx)",
                              PresetName(s.preset), rw, rh, ow, oh, static_cast<double>(ow) / rw);
            } else if (level >= 0 && size.first != 0 && target.first != 0 && target.first != output.first) {
                std::snprintf(ratio, sizeof(ratio), "%s: %u x %u -> %u x %u (%.2fx), scaled to %u x %u", PresetName(s.preset), size.first,
                              size.second, target.first, target.second, static_cast<double>(target.first) / size.first, output.first,
                              output.second);
            } else if (level >= 0 && size.first != 0) {
                std::snprintf(ratio, sizeof(ratio), "%s: %u x %u -> %u x %u (%.2fx)", PresetName(s.preset), size.first, size.second,
                              output.first, output.second, static_cast<double>(output.first) / size.first);
            } else {
                std::snprintf(ratio, sizeof(ratio), "%s: resolution chosen by the game -> %u x %u", PresetName(s.preset), output.first,
                              output.second);
            }
            ImGui::TextUnformatted(ratio);
            if (const auto live_status=LiveSwitchStatus(); !live_status.empty())
                ImGui::TextWrapped("%s",live_status.c_str());
            else ImGui::TextWrapped("%s", Status().c_str());
            if (const auto render_status=LiveRenderStatus(); !render_status.empty())
                ImGui::TextWrapped("%s",render_status.c_str());
            if (const std::string fg_status = FrameGenStatus(); !fg_status.empty()) {
                ImGui::TextWrapped("%s", fg_status.c_str());
            } else if (const std::string live_fg_status = LiveFrameGenStatus(); !live_fg_status.empty()) {
                ImGui::TextWrapped("%s", live_fg_status.c_str());
            } else if (FrameGen() == FrameGenMode::Fsr3) {
                ImGui::TextWrapped("Frame generation: one interpolated frame between real frames (FSR 3.1); the game runs at half the refresh rate.");
            } else if (FrameGen() == FrameGenMode::Fsr3Dynamic) {
                ImGui::TextWrapped("Frame generation: interpolated frames (FSR 3.1) only for the refreshes the game misses; none at 60 FPS.");
            } else if (IsMako(FrameGen())) {
                ImGui::TextWrapped("Frame generation: MAKO FG by Eugenio Segala (CC BY-NC 4.0, non-commercial), %s, %s.",
                                   FrameGen() == FrameGenMode::MakoDynamic ? "only for the refreshes the game misses" : "one frame between real frames",
                                   Libs::Graphics::MakoVariant::Current() == Libs::Graphics::MakoVariant::Kind::Program ? "MAKO FG's own program"
                                   : Libs::Graphics::MakoVariant::Current() == Libs::Graphics::MakoVariant::Kind::Game ? "Kyty's runtime on the game's motion vectors"
                                                                                                                       : "Kyty's runtime on FSR 3 optical flow");
            } else if (FrameGen() == FrameGenMode::Lsfg) {
                ImGui::TextWrapped("Frame generation: one interpolated frame between real frames (LSFG, Lossless Scaling's model from your own Lossless.dll); the game runs at half the refresh rate.");
            }
            if (level > 15) {
                ImGui::TextWrapped("Below 1920 x 1080 (the game's lowest built-in level) is experimental.");
            }
            if (s.output_h != 0 && s.upscaler == UpscalerKind::Game) {
                ImGui::TextWrapped("Output %dp applies to HLX; the game's FSR3 always outputs at the game's resolution.", s.output_h);
            } else if (s.output_h != 0 && level < 0) {
                ImGui::TextWrapped("Output %dp needs a fixed preset; with the game's dynamic resolution HLX outputs at the game's resolution.",
                                   s.output_h);
            }
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.28f, 1.0f)); // amber
            const bool live_render=LiveRenderAvailable();
            if (RenderSizeRestart()!=0 && !live_render) ImGui::TextWrapped("Restart the game to apply the selected render resolution.");
            if (live_render) {
                std::string list;
                for (const auto p: LiveRenderPresets()) list+=(list.empty()?"":", ")+std::string(PresetName(p));
                if (LiveRenderNextHeight(1) != 0) list = LiveRenderHeights();
                ImGui::TextWrapped("Available this session — %s. Resizing can pause the game for several seconds.", list.c_str());
                if (live_fg) ImGui::TextWrapped("Frame generation pauses during changes and resumes when Helix is ready. Game reconstruction leaves it off.");
                else if (!live) ImGui::TextWrapped("Upscaler and frame generation changes apply after restart.");
            } else if (live_pending >= 0) ImGui::TextWrapped("Wait for the current change to finish.");
            else if (live) ImGui::TextWrapped("Upscaler changes apply to this session.");
            else ImGui::TextWrapped("Changes to the upscaler or frame generation apply after restarting the game to avoid resource allocation failures.");
            ImGui::PopStyleColor();
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped(live_render?(live?"Left / Right: change render resolution or upscaler.":
                "Left / Right: change render resolution."):
                live?"Left / Right: switch upscaler live. Preset and output: launcher.":
                "Left / Right: stage change for next launch. Preset and output resolution: game settings in the launcher.");
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
    } else if (state.page == Page::Controllers) {
        const auto rows = ReadControllerRows();
        ImGui::TextDisabled("Left / Right: move to another player");
        row_height = 30.0f * scale;
        for (int i = 0; i < rows.count; ++i) {
            const auto& pad = rows.pads[static_cast<size_t>(i)];
            std::string value = pad.player < 0 ? "Unassigned" : "Player " + std::to_string(pad.player + 1);
            value += pad.wireless ? " | Wireless" : " | USB";
            if (pad.battery >= 0) value += " " + std::to_string(pad.battery) + "%";
            row(i, pad.name, value.c_str());
        }
        const int keyboard = Controller::KeyboardPlayerSetting();
        const auto mapping = keyboard == 0 ? "Shared" : "Player " + std::to_string(keyboard);
        row(rows.count, "Keyboard", mapping.c_str());
        row(rows.count + 1, "Back", nullptr);
    } else if (state.page == Page::Cheats) {
        ImGui::TextUnformatted("Cheats / Patches");
        const auto cheats = Loader::GamePatch::ListCheats();
        if (cheats.empty())
            ImGui::TextDisabled("%s", Loader::GamePatch::CheatStatus().c_str());
        // A patch file can hold more patches than fit on the screen (28 in one we use): only the rows that fit are
        // drawn, the window follows the selection, and a bar on the right shows where it is in the list.
        const int   total   = static_cast<int>(cheats.size()) + 1; // the patches and Back
        row_height          = 34.0f * scale;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {12.0f * scale, 4.0f * scale});
        ImGui::PushFont(nullptr, 19.0f * scale);
        const float spacing = 4.0f * scale;
        const float fixed   = 330.0f * scale;                       // title, header, hint lines, the note, padding
        const int   fit     = std::max(3, static_cast<int>((display.y * 0.92f - fixed) / (row_height + spacing)));
        const int   shown   = std::min(total, fit);
        static int  first   = 0;
        if (state.selected < first) first = state.selected;
        if (state.selected >= first + shown) first = state.selected - shown + 1;
        first = std::clamp(first, 0, total - shown);
        ImGui::PushFont(nullptr, 16.0f * scale);
        if (first > 0)
            ImGui::TextDisabled("^ %d more above", first);
        ImGui::PopFont();
        const float list_top = ImGui::GetCursorScreenPos().y;
        for (int index = first; index < first + shown; ++index) {
            if (index == total - 1) {
                row(index, "Back", nullptr);
                continue;
            }
            const auto& c = cheats[static_cast<size_t>(index)];
            // Applied is what is running; enabled is saved for the next launch.
            std::string value;
            if (c.applied != c.enabled) {
                value = c.enabled ? "ON (next)" : "OFF (next)";
            } else if (c.live) {
                value = c.enabled ? "ON  LIVE" : "OFF LIVE";
            } else {
                value = c.applied ? "ON  ACTIVE" : "OFF";
            }
            row(index, c.name.c_str(), value.c_str());
        }
        const float list_bottom = ImGui::GetCursorScreenPos().y - spacing;
        if (shown < total) {
            // the scroll bar, in the window's right padding
            const float x     = ImGui::GetWindowPos().x + ImGui::GetWindowSize().x - 12.0f * scale;
            const float track = list_bottom - list_top;
            const float thumb = std::max(track * static_cast<float>(shown) / static_cast<float>(total), 12.0f * scale);
            const float y     = list_top + (track - thumb) * static_cast<float>(first) / static_cast<float>(total - shown);
            auto*       draw  = ImGui::GetWindowDrawList();
            draw->AddRectFilled({x - 2.0f * scale, list_top}, {x + 2.0f * scale, list_bottom}, IM_COL32(255, 255, 255, 30),
                                2.0f * scale);
            draw->AddRectFilled({x - 3.0f * scale, y}, {x + 3.0f * scale, y + thumb}, IM_COL32(170, 200, 255, 200), 3.0f * scale);
        }
        ImGui::PushFont(nullptr, 16.0f * scale);
        if (first + shown < total)
            ImGui::TextDisabled("v %d more below", total - first - shown);
        ImGui::PopFont();
        ImGui::PopFont();
        ImGui::PopStyleVar();
        ImGui::Separator();
        ImGui::PushFont(nullptr, 16.0f * scale);
        if (state.selected >= 0 && state.selected < static_cast<int>(cheats.size()))
            ImGui::TextWrapped("%s", cheats[static_cast<size_t>(state.selected)].name.c_str());
        const auto message = CheatMessage();
        if (!message.empty())
            ImGui::TextWrapped("%s", message.c_str());
        else
            ImGui::TextWrapped("LIVE: applies immediately (guest threads paused safely). RESTART: boot-only patches.");
        ImGui::PopFont();
	} else {
		ImGui::TextUnformatted("Exit the game?");
		ImGui::TextDisabled("Progress the game has not saved is lost.");
		row(ConfirmExitGame, "Exit game", nullptr);
		row(ConfirmCancel, "Cancel", nullptr);
	}
	ImGui::Separator();
	ImGui::PushFont(nullptr, 17.0f * scale);
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
	ImGui::TextWrapped("Cross / Enter: select    Circle / Esc: back    PS / F10: close");
	ImGui::PopStyleColor();
	ImGui::PopFont();
	ImGui::End();
	ImGui::PopFont();
	ImGui::PopStyleVar(4);
	ImGui::PopStyleColor(2);
}

// 12-20 merge: Etisare's menu V2 housekeeping (menu-file migration, fallback notices, the image pipeline's plan
// file) has no counterpart in our menu; systemOverlay still calls the tick once a frame.
void GameMenuTick() noexcept {}

} // namespace Libs::Graphics
