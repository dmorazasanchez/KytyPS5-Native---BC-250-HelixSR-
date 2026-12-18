#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

namespace NativeUpscaler::HlxLifetime {

// Device startup waits for this observation even while admission is closed.
// A later change of encoding must drain the old layout before reuse.
enum class VariantAction { Wait, Retire, Compatible };
inline VariantAction ObserveVariant(std::atomic<int>& seen, int variant, bool ready, int layout) {
	seen.store(variant, std::memory_order_release);
	if (!ready) return VariantAction::Wait;
	return layout == variant ? VariantAction::Compatible : VariantAction::Retire;
}

struct Admission {
	uint64_t generation;
	bool ready, connected, healthy, retiring;

	bool Allows(uint64_t expected) const {
		return generation && generation == expected && ready && connected && healthy && !retiring;
	}
};

struct Arm {
	uint64_t id = 0, imports = 0;
	bool Matches(const Admission& now, uint64_t capture, uint64_t render, uint64_t current) const {
		return id && id == capture && render && render == current && now.Allows(imports);
	}
};

// A true return from boundary construction alone can mean guides or stand-in only.
inline bool HelperJob(uint64_t id, uint64_t actual, uint64_t gate, uint32_t ref, bool gated, uint64_t flag) {
	return id && actual == id && gate && ref == static_cast<uint32_t>(id) && gated && flag;
}

struct Use {
	uint64_t token = 0, frame = 0;
	double since = 0;
	int guides = -1;
	bool early = false;
};

// Producer lock required. Early tables and final tables have independent indices.
// A tracker carries the exact reservation, including across reconnects and 32-bit
// gate wrap. No queue ordering, time or helper response can complete another use.
template <size_t Slots>
class Uses {
	std::array<Use, 2 * Slots> entries {};
	uint64_t serial = 0;
	uint64_t generation = 0;
public:
	uint64_t Generation() const { return generation; }
	bool Open() {
		if (Count() || generation == UINT64_MAX) return false;
		++generation;
		return true;
	}
	unsigned Count() const {
		return std::count_if(entries.begin(), entries.end(), [](const Use& u) { return u.token != 0; });
	}
	double Oldest(double now) const {
		double first = now;
		for (const auto& u: entries) if (u.token) first = std::min(first, u.since);
		return now - first;
	}
	bool Available(uint64_t frame, bool early) const {
		return frame && !entries[frame % Slots + (early ? Slots : 0)].token;
	}
	uint64_t Reserve(uint64_t frame, bool early, int guides, double now) {
		if (!generation || !Available(frame, early) || serial >= UINT64_MAX / entries.size() - 1) return 0;
		const auto i = frame % Slots + (early ? Slots : 0);
		const auto token = ++serial * entries.size() + i;
		entries[i] = {token, frame, now, guides, early};
		return token;
	}
	Use Find(uint64_t token) const {
		const auto& u = entries[token % entries.size()];
		return token && u.token == token ? u : Use {};
	}
	Use Complete(uint64_t token, bool reached) {
		auto u = Find(token);
		if (!reached || !u.token) return {};
		entries[token % entries.size()] = {};
		return u;
	}
};

struct Import {
	uint64_t handle;
	bool mapped;
	uint64_t bytes;
};

template <class Unmap, class Free>
bool ReleaseImports(std::vector<Import>& imports, bool confirmed, Unmap unmap, Free release) {
	if (!confirmed) return false;
	std::erase_if(imports, [&](Import& resource) {
		if (resource.mapped && !unmap(resource.handle)) return false;
		resource.mapped = false;
		return release(resource.handle);
	});
	return imports.empty();
}

} // namespace NativeUpscaler::HlxLifetime
