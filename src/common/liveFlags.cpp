#include "common/liveFlags.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <filesystem>
#include <system_error>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <charconv>
#include <set>
#include <optional>
#include <thread>

namespace Common::Live {

namespace {

std::atomic<uint32_t>      g_generation {0};
std::mutex                 g_mutex;   // g_values, g_log
std::map<std::string, int> g_values;  // the live file's NAME=VALUE pairs
std::FILE*                 g_log = nullptr;

std::string Dir(const char* override_root, const char* xdg, const char* fallback) {
	if (const char* v = std::getenv(override_root); v != nullptr && *v != '\0') return v;
	if (const char* v = std::getenv(xdg); v != nullptr && *v != '\0') {
		return std::string(v) + "/KytyPS5-Native";
	}
	const char* home = std::getenv("HOME");
	return std::string(home != nullptr ? home : "/tmp") + fallback + "/KytyPS5-Native";
}

// Under g_mutex.
void WriteLocked(const char* line) {
	if (g_log == nullptr) {
		const std::string dir = Dir("KYTYPS5_STATE_ROOT", "XDG_DATA_HOME", "/.local/share") + "/logs";
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);
		g_log                 = std::fopen((dir + "/live.log").c_str(), "a");
		if (g_log == nullptr) {
			return;
		}
	}
	char             stamp[32];
	const std::time_t now = std::time(nullptr);
	std::tm          tm {};
	#ifdef _WIN32
	localtime_s(&tm, &now);
#else
	localtime_r(&now, &tm);
#endif
	std::strftime(stamp, sizeof(stamp), "%H:%M:%S", &tm);
	std::fprintf(g_log, "%s %s\n", stamp, line);
	std::fflush(g_log);
}

// Keep the fork's strict parsing and Safe Launch behavior; extend only known live switches.
std::optional<int> ParseValue(std::string_view name, std::string_view value) {
    int v=0;
    auto [end,err]=std::from_chars(value.data(),value.data()+value.size(),v);
    if (err!=std::errc{} || end!=value.data()+value.size()) return {};
    if (name=="KYTY_APR_DIRECT" || name=="KYTY_AMM_FAST_RESERVE") return v>=0 && v<=2 ? std::optional<int>(v) : std::nullopt;
    if (name=="KYTY_AUDIO_PROPAGATION_REFLECT") return v>=0 && v<=100 ? std::optional<int>(v) : std::nullopt;
    if (name=="KYTY_AMM_DEMOTE" || name=="KYTY_AMM_RESIDENT_PACK" || name=="KYTY_AMPR_CROSS_WAKE" || name=="KYTY_EVENT_FLAG_WAKE_UNLOCKED" || name=="KYTY_SEMAPHORE_WAKE_UNLOCKED" || name=="KYTY_AUDIO_PROPAGATION" || name=="KYTY_AUDIO_PROPAGATION_LOG") return v==0 || v==1 ? std::optional<int>(v) : std::nullopt;
    return {};
}

std::map<std::string, int> Parse(const std::string& path) {
	std::map<std::string, int> values;
	std::ifstream               in(path);
	for (std::string line; std::getline(in, line);) {
		if (const auto hash = line.find('#'); hash != std::string::npos) {
			line.resize(hash);
		}
		const auto eq = line.find('=');
		if (eq == std::string::npos) {
			continue;
		}
		auto trim = [](std::string s) {
			s.erase(0, s.find_first_not_of(" \t\r"));
			s.erase(s.find_last_not_of(" \t\r") + 1);
			return s;
		};
		const std::string name = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
		if (const auto v=ParseValue(name,value)) values[name]=*v;
	}
	return values;
}

void Poll(std::stop_token stop) {
	const std::string path = Dir("KYTYPS5_CONFIG_ROOT", "XDG_CONFIG_HOME", "/.config") + "/live";
	std::filesystem::file_time_type last {};
	uintmax_t last_size = 0;
	bool existed = false;
	while (!stop.stop_requested()) {
		std::error_code ec;
		const auto modified = std::filesystem::last_write_time(path, ec);
		const bool exists = !ec;
		const auto size = exists ? std::filesystem::file_size(path, ec) : 0;
		if (exists && ec) {
			std::this_thread::sleep_for(std::chrono::milliseconds(250));
			continue;
		}
		if (exists != existed || (exists && (modified != last || size != last_size))) {
			existed = exists;
			last = modified;
			last_size = size;
			auto values = exists ? Parse(path) : std::map<std::string, int> {};
			std::lock_guard lock(g_mutex);
			if (values != g_values) {
				std::string line = "[live] now:";
				for (const auto& [k, v]: values) {
					line += " " + k + "=" + std::to_string(v);
				}
				if (values.empty()) {
					line += " (none: the environment's values)";
				}
				g_values = std::move(values);
				g_generation.fetch_add(1, std::memory_order_acq_rel);
				WriteLocked(line.c_str());
				std::fprintf(stderr, "%s\n", line.c_str());
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(250));
	}
}

void StartOnce() {
	// A joined worker cannot access globals after their destruction. Safe launch ignores live overrides.
	static std::jthread worker([](std::stop_token stop) {
		const char* safe = std::getenv("KYTYPS5_SAFE_LAUNCH");
		if (safe == nullptr || safe[0] != '1') Poll(stop);
	});
}

} // namespace

uint32_t Generation() {
	StartOnce();
	return g_generation.load(std::memory_order_acquire);
}

int Lookup(const char* name, int fallback) {
	{
		std::lock_guard lock(g_mutex);
		if (const auto it = g_values.find(name); it != g_values.end()) {
			return it->second;
		}
	}
	if (const char* v = std::getenv(name); v != nullptr && *v != '\0') {
		if (const auto n=ParseValue(name,v)) return *n;
		return fallback;
	}
	return fallback;
}

void Stat(const char* line) {
	StartOnce();
	std::lock_guard lock(g_mutex);
	WriteLocked(line);
}

void StatOnce(const char* key, const char* line) {
    StartOnce();
    static std::set<std::string> seen;
    std::lock_guard lock(g_mutex);
    if (seen.size()<1024 && seen.insert(key).second) WriteLocked(line);
}

} // namespace Common::Live
