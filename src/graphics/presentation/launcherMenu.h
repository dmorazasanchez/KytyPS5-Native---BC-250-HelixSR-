#pragma once

// The launcher's own record of what was last picked in the PS menu (<game profile>.menu.json: {"upscaler":"...",
// "framegen":"..."}), so its settings page shows the choice and passes it at the next start. The core's menu file keeps
// every row as NAME=VALUE lines; the launcher reads these two only. KYTY_LAUNCHER_MENU names the file
// (beta/packaging/main-core-env.py); unset: nothing is written. Only a choice the player made is written, so a change of
// frame generation never pins an upscaler nobody picked.

#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace LauncherMenu {

// The launcher's name for a frame generation choice: it has one per MAKO FG variant.
inline std::string FrameGenName(std::string_view framegen, std::string_view mako_variant) {
	if (framegen != "mako") return std::string(framegen);
	return mako_variant == "game" ? "mako_game" : mako_variant == "program" ? "mako_program" : "mako_flow";
}

inline std::string ValueOf(const std::string& json, const char* key) {
	const std::string name = std::string("\"") + key + "\"";
	const size_t      at   = json.find(name);
	const size_t      from = at == std::string::npos ? at : json.find_first_not_of(" \t\r\n:", at + name.size());
	if (from == std::string::npos || json[from] != '"') return {};
	const size_t to = json.find('"', from + 1);
	return to == std::string::npos ? std::string {} : json.substr(from + 1, to - from - 1);
}

// An empty choice keeps what the file says; without any choice the file is not touched.
inline bool Save(const char* path, const std::string& upscaler, const std::string& framegen) {
	if (path == nullptr || path[0] == '\0' || (upscaler.empty() && framegen.empty())) return false;
	std::string old;
	if (FILE* f = std::fopen(path, "r")) {
		char         buffer[1024];
		const size_t n = std::fread(buffer, 1, sizeof(buffer), f);
		old.assign(buffer, n);
		std::fclose(f);
	}
	const std::string up = upscaler.empty() ? ValueOf(old, "upscaler") : upscaler;
	const std::string fg = framegen.empty() ? ValueOf(old, "framegen") : framegen;
	std::string       json = "{";
	if (!up.empty()) json += "\"upscaler\":\"" + up + "\"";
	if (!fg.empty()) json += std::string(json.size() > 1 ? "," : "") + "\"framegen\":\"" + fg + "\"";
	json += "}\n";
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
	const std::string tmp = std::string(path) + ".new";
	FILE*             f   = std::fopen(tmp.c_str(), "w");
	if (f == nullptr) return false;
	const bool written = std::fwrite(json.data(), 1, json.size(), f) == json.size();
	return std::fclose(f) == 0 && written && std::rename(tmp.c_str(), path) == 0;
}

} // namespace LauncherMenu
