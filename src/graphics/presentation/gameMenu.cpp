#include "graphics/presentation/gameMenu.h"

#include "common/emulatorConfig.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/presentation/exitVideo.h"
#include "loader/gamePatch.h"
#include "loader/graphicsSettings.h"
#include "libs/controller.h"
#include "graphics/presentation/performanceOverlay.h"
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
#include <mutex>
#include <string>

namespace Libs::Graphics {

namespace {

enum class Page : uint8_t { Closed, Main, Graphics, Cheats, Upscaling, Controllers, ConfirmExit };

enum MainItem : int { ItemResume, ItemMonitoring, ItemGraphics, ItemUpscaling, ItemCheats, ItemControllers, ItemExit, MainItemCount };
enum UpscalingItem : int { UpItemUpscaler, UpItemFrameGen, UpItemBack, UpItemCount }; // resolution/preset: per-game settings, before launch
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
// Window thread only: Share and Options held, for the combination.
bool g_back_down  = false;
bool g_start_down = false;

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
        return NativeUpscaler::TitleSupported() ? static_cast<int>(UpItemCount) : 1; // Back only
    }
    if (state.page == Page::Cheats) {
        return static_cast<int>(Loader::GamePatch::ListCheats().size()) + 1; // Back
    }
    if (state.page == Page::Controllers) return ReadControllerRows().count + 2;
    return state.page == Page::ConfirmExit ? static_cast<int>(ConfirmItemCount) :
                                             static_cast<int>(MainItemCount);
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
	static const char* const kUpscaler[] = {"game", "hlx_fsr4", "hlx_dlss_e"};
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
	                         ? (fg == FrameGenMode::Off ? "off" : fg == FrameGenMode::Fsr3Dynamic ? "fsr3_dynamic" : "fsr3")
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

// Keep resource allocation stable in gameplay. Changes are staged in the
// per-title menu sidecar and applied by the launcher on the next launch.
int g_pending_upscaler = -1;
int g_pending_framegen = -1;
void StepUpscaling(int item, int step) {
    using namespace NativeUpscaler;
    const auto* path = std::getenv("KYTY_MENU_SETTINGS");
    if (!path || !*path) return;
    if (item == UpItemFrameGen) {
        const int n = static_cast<int>(FrameGenMode::Fsr3Dynamic);
        const int old = g_pending_framegen >= 0 ? g_pending_framegen : static_cast<int>(FrameGen());
        g_pending_framegen = (old + (step < 0 ? n - 1 : 1)) % n;
        SaveMenuChoice(false, true, -1, g_pending_framegen);
    } else if (item == UpItemUpscaler) {
        const int n = static_cast<int>(UpscalerKind::Count);
        const int old = g_pending_upscaler >= 0 ? g_pending_upscaler : static_cast<int>(CurrentSettings().upscaler);
        g_pending_upscaler = (old + (step < 0 ? n - 1 : 1)) % n;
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
			default: break;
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
        if (!NativeUpscaler::TitleSupported() || state.selected == UpItemBack) {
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
	return g_revision.load(std::memory_order_acquire) + Controller::PadRouterRevision();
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
        if (!TitleSupported()) {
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
            const auto pending_up = g_pending_upscaler >= 0 ? static_cast<UpscalerKind>(g_pending_upscaler) : s.upscaler;
            const std::string up = std::string("< ") + UpscalerName(pending_up) + " >" + (g_pending_upscaler >= 0 ? " (restart)" : "");
            row(UpItemUpscaler, "Upscaler", up.c_str());
            const auto pending_fg = g_pending_framegen >= 0 ? static_cast<FrameGenMode>(g_pending_framegen) : FrameGen();
            const std::string fg = std::string("< ") + FrameGenName(pending_fg) + " >" + (g_pending_framegen >= 0 ? " (restart)" : "");
            row(UpItemFrameGen, "Frame generation", fg.c_str());
            row(UpItemBack, "Back", nullptr);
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
            ImGui::TextWrapped("%s", Status().c_str());
            if (const std::string fg_status = FrameGenStatus(); !fg_status.empty()) {
                ImGui::TextWrapped("%s", fg_status.c_str());
            } else if (FrameGen() == FrameGenMode::Fsr3) {
                ImGui::TextWrapped("Frame generation: one interpolated frame between real frames (FSR 3.1); the game runs at half the refresh rate.");
            } else if (FrameGen() == FrameGenMode::Fsr3Dynamic) {
                ImGui::TextWrapped("Frame generation: interpolated frames (FSR 3.1) only for the refreshes the game misses; none at 60 FPS.");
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
            if (RenderSizeRestart()!=0) ImGui::TextWrapped("Restart the game to apply the selected render resolution.");
            ImGui::TextWrapped("Changes to the upscaler or frame generation apply after restarting the game to avoid resource allocation failures.");
            ImGui::PopStyleColor();
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("Left / Right: stage change for next launch. Preset and output resolution: game settings in the launcher.");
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
            ImGui::TextWrapped("LIVE: safe one-byte patch only. Code hooks require game restart.");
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

} // namespace Libs::Graphics
