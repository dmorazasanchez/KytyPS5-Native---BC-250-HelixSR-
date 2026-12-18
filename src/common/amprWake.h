#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace Common {
// No pointer to a CommandEngine escapes its lifetime. Only the signal is
// shared, and Detach drains all accesses before either CV can be destroyed.
struct AmprSignal {
	std::atomic<uint64_t> events {0};
	std::condition_variable workers, sleepers;

	void Notify() {
		events.fetch_add(1, std::memory_order_release);
		workers.notify_one();
		sleepers.notify_one();
	}
};

class AmprWake {
public:
	void Attach(bool mapper, AmprSignal& signal) {
		std::lock_guard lock(m_mutex);
		m_slots[mapper] = &signal;
	}
	void Detach(bool mapper) {
		std::lock_guard lock(m_mutex);
		m_slots[mapper] = nullptr;
	}
	bool PokeOther(bool mapper, bool enabled) {
		if (!enabled) return false;
		std::lock_guard lock(m_mutex);
		auto* signal = m_slots[!mapper];
		if (!signal) return false;
		signal->Notify(); // never take the peer's queue lock
		return true;
	}

private:
	std::mutex m_mutex;
	AmprSignal* m_slots[2] {};
};
} // namespace Common
