#ifndef KYTY_LOADER_GRAPHICS_SETTINGS_H_
#define KYTY_LOADER_GRAPHICS_SETTINGS_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace Loader {

struct Program;

namespace GraphicsSettings {

enum class ApplyMode : uint8_t {
	Live,
	ReloadRequired,
	RestartRequired,
};

enum class ControlKind : uint8_t {
	Toggle,
	Selector,
	FloatSlider,
	IntSlider,
};

struct SettingView {
	std::string              id;
	std::string              category;
	std::string              label;
	std::string              description;
	ControlKind              kind       = ControlKind::Toggle;
	ApplyMode                apply_mode = ApplyMode::RestartRequired;
	std::vector<std::string> choices;
	double                   min_value          = 0.0;
	double                   max_value          = 1.0;
	double                   step               = 1.0;
	bool                     has_override       = false;
	double                   desired_value      = 0.0;
	bool                     staged_has_override = false;
	bool                     staged_differs      = false; // chosen in the menu, not applied yet
	double                   staged_value       = 0.0;
	bool                     effective_known    = false;
	double                   effective_value    = 0.0;
	bool                     original_known     = false;
	double                   original_value     = 0.0;
	bool                     pending_restart    = false;
	bool                     overwritten_by_game = false;
	bool                     conflict           = false;
	std::string              conflict_reason;
	std::string              formatted_staged;
	std::string              formatted_desired;
	std::string              formatted_effective;
	std::string              formatted_original;
	std::string              unit_suffix;
};

struct MenuSnapshot {
	bool                     supported = false;
	bool                     active    = false; // the same, as the menu asks for it
	std::string              title_id;
	std::string              version;
	std::string              game_name;
	std::string              status_message;
	std::string              conflict_summary;
	std::string              last_action_message;
	bool                     has_staged_changes  = false;
	bool                     any_pending_restart = false;
	bool                     has_last_working    = false;
	bool                     any_overrides       = false;
	std::vector<std::string> categories;
	std::vector<SettingView> settings;
};

// Called from RuntimeLinker::Execute after GamePatch::Apply and before RunEntry.
void Initialize(Program* main_program, const std::filesystem::path& render_preset_path);

// Called from RuntimeLinker::Clear on shutdown.
void Clear();

// Fast-path flip synchronization boundary (called from VideoOutSubmitFlip / VideoOutSubmitEopFlip).
// Performs a single relaxed atomic check when idle; zero polling or background threads.
void OnFrameBoundary();

// Thread-safe immutable snapshot for the in-game PS-button ImGui menu.
[[nodiscard]] MenuSnapshot Snapshot();

// Menu actions (called from the window/menu thread; never mutate guest memory directly).
bool StageStep(const std::string& id, int delta);
bool ApplyStaged(std::string* message);
[[nodiscard]] uint64_t Revision() noexcept; // changes when Snapshot() may show something new
bool SaveCustomConfig(std::string* message);
inline bool SaveConfig(std::string* message) { return SaveCustomConfig(message); }
bool RestoreOriginal(std::string* message);
inline bool RestoreGameValues(std::string* message) { return RestoreOriginal(message); }
bool RecoverLastWorking(std::string* message);
void RefreshReadbackNow();

// Startup-only file redirection for titles that read graphics convars from an engine cmdline file
// (Demon's Souls PPSA01341 packagecmdlineargs.txt). No-op for all other files and titles.
[[nodiscard]] std::filesystem::path   RedirectReadFile(const std::filesystem::path& real);
[[nodiscard]] std::optional<uint64_t> RedirectedFileSize(const std::filesystem::path& real);

} // namespace GraphicsSettings

} // namespace Loader

#endif // KYTY_LOADER_GRAPHICS_SETTINGS_H_
