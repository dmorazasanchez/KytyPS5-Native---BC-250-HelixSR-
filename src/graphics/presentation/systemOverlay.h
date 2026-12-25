#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_SYSTEMOVERLAY_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_SYSTEMOVERLAY_H_

#include "common/common.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>

union SDL_Event;
struct SDL_Window;

namespace Libs::Vr {
class HeadsetOverlay;
} // namespace Libs::Vr

namespace Libs::Graphics {

struct GraphicContext;

struct SystemOverlayVisualState {
	bool     active;
	uint64_t revision; // includes the external overlay's picture count
	bool     external = false; // KYTY_EXTERNAL_OVERLAY_SHM's picture shows (externalOverlay.h): keep the swapchain
};

void                     InitializeSplashScreen(const std::filesystem::path& sce_sys,
                                                const std::filesystem::path& overlay = {});
void                     HideSplashScreen();
void                     InitializeSystemOverlayInput(SDL_Window* window);
void                     ShutdownSystemOverlayInput();
bool                     ProcessSystemOverlayInput(const SDL_Event& event);
SystemOverlayVisualState GetSystemOverlayVisualState() noexcept;
void                     NotifyTrophyUnlocked(std::string_view name, int32_t grade,
                                              std::span<const std::byte> icon_png);
// A message in the trophy toast, without a cup: "update available" (KytyPS5-Native). The launch
// wrapper passes them in KYTY_NOTICE_TITLE / KYTY_NOTICE_TEXT (a line each); they show once the game
// is up.
void                     NotifySystemMessage(std::string_view title, std::string_view text);

class SystemOverlay final {
public:
	explicit SystemOverlay(GraphicContext& graphics);
	~SystemOverlay();
	KYTY_CLASS_NO_COPY(SystemOverlay);

	[[nodiscard]] bool PrepareFrame(vk::Extent2D extent, vk::Format format, uint32_t image_count);
	void               Record(vk::CommandBuffer command, vk::ImageView target);
	// After Record, outside of rendering: the same frame again, without what lies behind the menu, into the headset's
	// picture. False when none is due or nothing changed; else the caller hands over the tick of its submission.
	[[nodiscard]] bool RecordForHeadset(vk::CommandBuffer command, Vr::HeadsetOverlay& headset);
	void               ReleaseVulkan();

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_SYSTEMOVERLAY_H_
