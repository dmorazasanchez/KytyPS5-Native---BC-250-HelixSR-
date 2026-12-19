#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_GAMEMENU_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_GAMEMENU_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

union SDL_Event;
struct ImFont;
struct ImTextureData;

namespace Libs::Graphics {

// The in-game menu (KytyPS5-Native): the PS button, Share and Options together, or F10 opens it over
// the game, as the PS5's own menu. Resume, monitoring (the performance overlay) and leaving the game,
// all from a gamepad, with nothing of Steam running.

// Window thread. True when the event was the menu's (the game does not get it). Button releases
// always go on to the game, so nothing stays held there while the menu is open.
bool ProcessGameMenuInput(const SDL_Event& event);

[[nodiscard]] bool     GameMenuOpen() noexcept;
// menu V2, window thread, after ProcessGameMenuInput: 1 the menu has just opened (the game is to see every pad at
// rest), 2 it has just closed (the game is to see the sticks and triggers as they are now), 0 nothing to do. Once each.
[[nodiscard]] int      TakeGameMenuPadSync() noexcept;
[[nodiscard]] uint64_t GameMenuRevision() noexcept;
// menu V2 is on (the default; read once). The overlay then loads the menu's font and hands it over (null: ImGui's own font).
[[nodiscard]] bool     GameMenuV2() noexcept;
void                   SetGameMenuFont(ImFont* font) noexcept;
// The menu's font (null before SetGameMenuFont or with menu V1): the performance overlay draws with it too.
[[nodiscard]] ImFont*  GameMenuFont() noexcept;
// The running game from param.sfo: its name (the trademark signs dropped, past 48 bytes cut at a character), title
// ID and version; empty until param.sfo has been loaded (read again until then). Present thread.
struct RunningTitleInfo {
	std::string name;
	std::string id;
	std::string version;
};
[[nodiscard]] const RunningTitleInfo& RunningTitle() noexcept;
// The local time as HH:MM.
[[nodiscard]] std::string ClockNow();
// Present thread: the overlay is to draw a frame although nothing shows (the menu just closed and its trophy icons
// are still to be released by the backend).
[[nodiscard]] bool     GameMenuWantsFrame() noexcept;
// Present thread, every overlay frame (also when nothing draws): the menu file's move to the image pipeline's keys
// once at start (ImagePipeline::MigrateMenu); the plan file for the Decky plugin (every 5 s when it changed).
void                   GameMenuTick() noexcept;
// Present thread, inside the ImGui frame: a PNG decoded and shrunk to px x px (area average), registered with ImGui
// as a user texture; null when it cannot be decoded. Shared by the menu's trophy list and the trophy popup.
[[nodiscard]] std::unique_ptr<ImTextureData> DecodeMenuIcon(const std::vector<std::byte>& png, int px);

// Present thread, between ImGui::NewFrame() and ImGui::Render().
void DrawGameMenu(vk::Extent2D extent);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_GAMEMENU_H_
