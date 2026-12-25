#include "graphics/presentation/launcherMenu.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {
void Check(bool ok, const char* what) {
	if (!ok) {
		std::fprintf(stderr, "LauncherMenuTests: %s\n", what);
		std::exit(1);
	}
}
std::string Read(const std::filesystem::path& p) {
	std::ifstream f(p);
	return {std::istreambuf_iterator<char>(f), {}};
}
} // namespace

int main() {
	namespace fs   = std::filesystem;
	const fs::path dir  = fs::temp_directory_path() / ("kyty-launcher-menu-" + std::to_string(std::rand()) + "-" + std::to_string(reinterpret_cast<size_t>(&dir)));
	const fs::path file = dir / "profiles" / "game.json.menu.json";
	const auto     path = file.string();

	Check(!LauncherMenu::Save(nullptr, "game", "off"), "no path: nothing");
	Check(!LauncherMenu::Save(path.c_str(), "", "") && !fs::exists(file), "no choice: no file");
	Check(LauncherMenu::Save(path.c_str(), "", "native_motion"), "saved");
	Check(Read(file) == "{\"framegen\":\"native_motion\"}\n", "frame generation alone pins no upscaler");
	Check(LauncherMenu::Save(path.c_str(), "hlx_fsr4", ""), "saved");
	Check(Read(file) == "{\"upscaler\":\"hlx_fsr4\",\"framegen\":\"native_motion\"}\n", "the other choice stays");
	{
		std::ofstream(file) << "{\n  \"upscaler\": \"hlx_dlss_e\",\n  \"framegen\": \"fsr3\"\n}\n"; // (as the launcher writes it)
	}
	Check(LauncherMenu::Save(path.c_str(), "", "off"), "saved");
	Check(Read(file) == "{\"upscaler\":\"hlx_dlss_e\",\"framegen\":\"off\"}\n", "the launcher's own spacing is read");

	Check(LauncherMenu::FrameGenName("mako", "") == "mako_flow", "mako");
	Check(LauncherMenu::FrameGenName("mako", "game") == "mako_game", "mako game");
	Check(LauncherMenu::FrameGenName("mako", "program") == "mako_program", "mako program");
	Check(LauncherMenu::FrameGenName("native_motion", "game") == "native_motion", "others as they are");
	fs::remove_all(dir);
	return 0;
}
