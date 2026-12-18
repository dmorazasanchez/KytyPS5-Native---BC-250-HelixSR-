#ifndef EMULATOR_SRC_COMMON_LIVEFLAGS_H_
#define EMULATOR_SRC_COMMON_LIVEFLAGS_H_

#include <atomic>
#include <cstdint>

namespace Common::Live {

// Switches that can change while a game runs, for A/B tests within one session (one drive instead of two).
// ${KYTYPS5_CONFIG_ROOT}/live (or the native XDG config path) holds NAME=VALUE lines (# starts a comment); a thread re-reads it
// every 250 ms when it changes. A name there wins over the same environment variable; a name not there (or the file
// gone) falls back to the environment, then to the default. Every change, and every Stat line, goes to
// ${KYTYPS5_STATE_ROOT}/logs/live.log (or the native XDG data path) with the time, whatever KYTYPS5_LOG says.

// The current generation: it moves on whenever the file's values change.
uint32_t Generation();
// NAME's value now: the live file, else the environment (integer), else `fallback`.
int Lookup(const char* name, int fallback);
// One line (a statistic, a marker) into live.log, with the time.
void Stat(const char* line);
// The same, once per `key` for the whole run (what a title asks for: a value seen first is worth a line, a
// repeat is not). At most 1024 keys.
void StatOnce(const char* key, const char* line);

// A switch read on a hot path: one relaxed load while nothing changed.
class Int {
public:
	constexpr Int(const char* name, int fallback): m_name(name), m_fallback(fallback) {}
	int Get() const {
		const uint32_t g = Generation();
		if (m_seen.load(std::memory_order_acquire) != g) {
			m_value.store(Lookup(m_name, m_fallback), std::memory_order_relaxed);
			m_seen.store(g, std::memory_order_release);
		}
		return m_value.load(std::memory_order_relaxed);
	}

private:
	const char*                   m_name;
	int                           m_fallback;
	mutable std::atomic<uint32_t> m_seen {UINT32_MAX};
	mutable std::atomic<int>      m_value {0};
};

} // namespace Common::Live

#endif // EMULATOR_SRC_COMMON_LIVEFLAGS_H_
