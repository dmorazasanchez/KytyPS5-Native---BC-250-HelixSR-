// HLX FSR 4's shader set ("tier") and its skip list, from HelixSR's HLX_FSR.log, for the Home menu's status line.
// Header-only and free of Kyty dependencies, so it is tested on its own (tests/NativeGpuHlxSkipNoteTests.cpp).
//
// HelixSR (3.4.1) tries its prebuilt shader sets in order (tier 0 first on a BC-250). When the game ends while one is
// being built, the DLL writes "tier <n> d3d12core <bytes>" to HLX_FSR_skip.txt next to itself and leaves that tier out
// at every later start; its log then says so, before the tier it does run:
//   [12:52:47.829000] [I] HLX-FSR-4 own runtime: tier 0 skipped, the game ended while it was being built on this Proton
//   or driver (delete HLX_FSR_skip.txt to try it again)
//   [13:22:08.707000] [I] HLX-FSR-4 own runtime active: fast-m-std-k03 (tier 0), output 3840x2160, max render ...
// Its Vulkan DLL keeps a list of its own, HLX_FSR_vk_skip.txt ("tier <n> driver <version>"), and logs
//   HLX FSR 4 (Vulkan): tier 0 skipped: the game ended while it was being built on this driver (delete ...)
//   HLX FSR 4 (Vulkan): active: pascal-m-std-k01 (tier 1), output 3840x2160, max render ...
// The DLL writes the log anew at each load; only the part after the last "HLX-FSR-4 loaded" line is read, so a log
// appended to reads right too.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace NativeUpscaler::HlxSkip {

struct LogFacts {
	int              active_tier = -1; // the tier running ("own runtime active"), -1: not (yet) in the log
	std::string      active_set;       // its shader set's name (fast-m-std-k03, pascal-m-std-k03, ...)
	std::vector<int> skipped;          // tiers left out by the skip list before it, in the log's order
};

inline constexpr std::string_view kLoaded   = "HLX-FSR-4 loaded";
inline constexpr std::string_view kActive   = "own runtime active: ";
inline constexpr std::string_view kSkipped  = "own runtime: tier ";
inline constexpr std::string_view kSkipWhy  = " skipped, the game ended while it was being built";
inline constexpr std::string_view kVkLoaded  = "HLX FSR 4 (Vulkan): loaded";
inline constexpr std::string_view kVkActive  = "HLX FSR 4 (Vulkan): active: ";
inline constexpr std::string_view kVkSkipped = "HLX FSR 4 (Vulkan): tier ";
inline constexpr std::string_view kVkSkipWhy = " skipped: the game ended while it was being built";
inline constexpr size_t           kMaxBytes = 64 * 1024; // the log's tail read (a load's lines are well under 4 KB)

// The digits at `s`, or -1.
inline int ParseTier(std::string_view s) {
	if (s.empty() || s[0] < '0' || s[0] > '9') return -1;
	int v = 0;
	for (size_t i = 0; i < s.size() && s[i] >= '0' && s[i] <= '9' && v < 1000; i++) v = v * 10 + (s[i] - '0');
	return v;
}

inline LogFacts Parse(std::string_view text) {
	const size_t d3d = text.rfind(kLoaded), vk = text.rfind(kVkLoaded);
	const bool   vulkan = vk != std::string_view::npos && (d3d == std::string_view::npos || vk > d3d);
	const auto   active = vulkan ? kVkActive : kActive, skipped = vulkan ? kVkSkipped : kSkipped, why = vulkan ? kVkSkipWhy : kSkipWhy;
	if (const size_t at = vulkan ? vk : d3d; at != std::string_view::npos) {
		const size_t start = text.rfind('\n', at);
		text.remove_prefix(start == std::string_view::npos ? 0 : start + 1);
	}
	LogFacts f;
	while (!text.empty()) {
		const size_t     nl   = text.find('\n');
		std::string_view line = text.substr(0, nl);
		text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
		if (const size_t a = line.find(active); a != std::string_view::npos) {
			std::string_view rest = line.substr(a + active.size()); // "<set> (tier <n>), output ..."
			const size_t     t    = rest.find(" (tier ");
			if (t == std::string_view::npos) continue;
			const int tier = ParseTier(rest.substr(t + 7));
			if (tier < 0) continue;
			f.active_tier = tier;
			f.active_set  = std::string(rest.substr(0, t));
			break; // the skip lines come before it
		}
		if (const size_t s = line.find(skipped); s != std::string_view::npos && line.find(why) != std::string_view::npos) {
			const int tier = ParseTier(line.substr(s + skipped.size()));
			if (tier >= 0) f.skipped.push_back(tier);
		}
	}
	return f;
}

// "tier <n> (skip list)" when the skip list made HLX FSR 4 leave out a tier it tries before the one running; else empty
// (tier 0 running, no skip line, or the log has no running tier yet).
inline std::string Note(const LogFacts& f) {
	if (f.active_tier <= 0 || f.skipped.empty()) return {};
	char buf[48];
	std::snprintf(buf, sizeof(buf), "tier %d (skip list)", f.active_tier);
	return buf;
}

// Its log's tail: at most kMaxBytes from the end, empty when it cannot be read.
inline std::string ReadTail(const char* path) {
	std::string out;
	FILE*       f = std::fopen(path, "rb");
	if (f == nullptr) return out;
	if (std::fseek(f, 0, SEEK_END) == 0) {
		const long size = std::ftell(f);
		const long from = size > static_cast<long>(kMaxBytes) ? size - static_cast<long>(kMaxBytes) : 0;
		if (size > 0 && std::fseek(f, from, SEEK_SET) == 0) {
			out.resize(static_cast<size_t>(size - from));
			out.resize(std::fread(out.data(), 1, out.size(), f));
		}
	}
	std::fclose(f);
	return out;
}

} // namespace NativeUpscaler::HlxSkip
