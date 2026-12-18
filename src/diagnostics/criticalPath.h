#pragma once

#include <cstdint>

#if defined(__linux__)
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

namespace Kyty::CriticalPath {

enum class Wait : uint64_t {
	Futex, EventQueue, Mutex, Condvar, Semaphore, Sleep, Flip, Vblank, Apr, Amm, EventFlag, Count
};

enum class Event : uint64_t {
	Enqueue = 1, RewindStop, RewindSeen, Fragment, Translate, Append, Handoff, Tracker,
	Calibration, Flip, Thread, ThreadCpu, ThreadWait, Unobserved, ClockConfig, Preparation, EopFlip,
	PadSample, FrameBoundary, Present, FgGpu, DynamicTick, PresentSubmit, FgInput, RewindSet
};

#if defined(__linux__)

inline uint64_t Now(clockid_t clock = CLOCK_MONOTONIC) {
	timespec ts {};
	return clock_gettime(clock, &ts) == 0 ? uint64_t(ts.tv_sec) * 1000000000 + uint64_t(ts.tv_nsec) : 0;
}

// Fixed-width, append-only recording. Publish the type last so a stopped producer leaves a hole
// rather than a partially valid record. Storage and thread slots are bounded for the life of the run.
struct Record {
	uint64_t type;
	uint64_t data[7];
};
static_assert(sizeof(Record) == 64);

struct WaitTotals {
	std::atomic<uint64_t> wall {}, cpu {}, count {}, polls {};
};

struct ThreadState {
	std::atomic<bool> live {};
	uint64_t guest = 0, tid = 0;
	clockid_t clock {};
	std::atomic<uint64_t> version {}, active {}, active_wall {}, active_cpu {};
	std::array<WaitTotals, static_cast<size_t>(Wait::Count)> waits {};
};

class Recorder {
public:
	static Recorder* Open() {
		const char* path = std::getenv("KYTY_CRITICAL_PATH_DIR");
		if (path == nullptr || path[0] != '/') {
			std::fprintf(stderr, "[critical-path] requires an existing absolute KYTY_CRITICAL_PATH_DIR\n");
			return nullptr;
		}
		unsigned long period = 1;
		if (const char* value = std::getenv("KYTY_CRITICAL_PATH_GPU_EVERY")) {
			char* end = nullptr;
			period = std::strtoul(value, &end, 10);
			if (end == value || *end != '\0' || period > 65536) {
				std::fprintf(stderr, "[critical-path] GPU_EVERY must be 0..65536\n");
				return nullptr;
			}
		}
		unsigned long size_mib = 512;
		if (const char* value = std::getenv("KYTY_CRITICAL_PATH_MIB")) {
			char* end = nullptr;
			errno = 0;
			size_mib = std::strtoul(value, &end, 10);
			if (errno != 0 || end == value || *end != '\0' || size_mib < 16 || size_mib > 1024) {
				std::fprintf(stderr, "[critical-path] MIB must be 16..1024\n");
				return nullptr;
			}
		}
		const size_t bytes = size_t(size_mib) * 1024 * 1024;
		const int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		const int fd = dir < 0 ? -1 : openat(dir, "critical-path.p0", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (dir >= 0) {
			close(dir);
		}
		if (fd < 0) {
			std::fprintf(stderr, "[critical-path] cannot create exclusive trace (%s)\n", std::strerror(errno));
			return nullptr;
		}
		const int allocated = posix_fallocate(fd, 0, bytes);
		void* area = allocated == 0 ? mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
		close(fd);
		if (area == MAP_FAILED) {
			std::fprintf(stderr, "[critical-path] cannot reserve %zu bytes\n", bytes);
			return nullptr;
		}
		auto* recorder = new Recorder(static_cast<Record*>(area), period, bytes / sizeof(Record));
		std::fprintf(stderr, "[critical-path] reserved %lu MiB, %zu event slots\n", size_mib, bytes / sizeof(Record) - 1);
		// The emulator's detached GPU threads can still log during teardown. The mapping and sampler
		// have process lifetime, just like their producers.
		pthread_t monitor;
		if (pthread_create(&monitor, nullptr, &Monitor, recorder) == 0) {
			pthread_detach(monitor);
		} else {
			std::fprintf(stderr, "[critical-path] periodic thread sampling unavailable\n");
		}
		return recorder;
	}

	void Put(Event type, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0,
	         uint64_t e = 0, uint64_t f = 0, uint64_t g = 0) {
		const uint64_t index = std::atomic_ref(m_records[0].data[2]).fetch_add(1, std::memory_order_relaxed);
		if (index >= m_capacity - 1) {
			return;
		}
		auto& record = m_records[index + 1];
		record = {0, {a, b, c, d, e, f, g}};
		std::atomic_ref(record.type).store(static_cast<uint64_t>(type), std::memory_order_release);
	}

	uint64_t NextId() { return m_next_id.fetch_add(1, std::memory_order_relaxed); }

	[[nodiscard]] uint64_t GpuEvery() const { return m_gpu_every; }

	ThreadState* Register(uint64_t guest, uint64_t tid, const char* name) {
		const size_t index = m_registered.fetch_add(1, std::memory_order_relaxed);
		if (index >= m_threads.size()) {
			Put(Event::Unobserved, 0, Now(), 1);
			return nullptr;
		}
		auto& state = m_threads[index];
		if (pthread_getcpuclockid(pthread_self(), &state.clock) != 0) {
			Put(Event::Unobserved, 0, Now(), 2);
			return nullptr;
		}
		state.guest = guest;
		state.tid = tid;
		ThreadName(guest, tid, name);
		Snapshot(state);
		state.live.store(true, std::memory_order_release);
		return &state;
	}

	void ThreadName(uint64_t guest, uint64_t tid, const char* name) {
		uint64_t words[4] {};
		std::memcpy(words, name, std::min<size_t>(std::strlen(name), sizeof(words)));
		Put(Event::Thread, guest, tid, Now(), words[0], words[1], words[2], words[3]);
	}

	void Snapshot(ThreadState& state) {
		for (int retry = 0; retry < 3; ++retry) {
			const auto version = state.version.load(std::memory_order_seq_cst);
			if ((version & 1) != 0) {
				continue;
			}
			const uint64_t before = Now();
			const uint64_t cpu = Now(state.clock);
			const uint64_t after = Now();
			const uint64_t active = state.active.load();
			std::array<std::array<uint64_t, 4>, static_cast<size_t>(Wait::Count)> values {};
			for (size_t i = 0; i < values.size(); ++i) {
				const auto& total = state.waits[i];
				values[i] = {total.wall.load(), total.cpu.load(), total.count.load(), total.polls.load()};
			}
			if (state.version.load(std::memory_order_seq_cst) != version || cpu == 0 || before == 0 || after < before) {
				continue;
			}
			if (active != 0) {
				const auto wall0 = state.active_wall.load();
				const auto cpu0 = state.active_cpu.load();
				if (state.version.load(std::memory_order_seq_cst) != version || wall0 > after || cpu0 > cpu) {
					continue;
				}
				values[active - 1][0] += after - wall0;
				values[active - 1][1] += cpu - cpu0;
			}
			Put(Event::ThreadCpu, state.guest, state.tid, after, cpu, after - before, active);
			for (size_t i = 0; i < values.size(); ++i) {
				const auto& v = values[i];
				if (v[0] != 0 || v[2] != 0 || v[3] != 0) {
					Put(Event::ThreadWait, state.guest, after, i, v[0], v[1], v[2], v[3]);
				}
			}
			return;
		}
	}

private:
	static void* Monitor(void* data) {
		auto* recorder = static_cast<Recorder*>(data);
		unsigned warned = 0;
		while (true) {
			std::this_thread::sleep_for(std::chrono::seconds(2));
			const uint64_t attempted = std::atomic_ref(recorder->m_records[0].data[2]).load(std::memory_order_relaxed);
			const uint64_t slots = recorder->m_capacity - 1;
			const unsigned level = attempted >= slots ? 3 : attempted >= slots * 95 / 100 ? 2 : attempted >= slots * 80 / 100 ? 1 : 0;
			if (level > warned) {
				warned = level;
				std::fprintf(stderr, "[critical-path] %s: %llu/%llu events attempted%s\n", level == 3 ? "FULL" : level == 2 ? "95% capacity" : "80% capacity", static_cast<unsigned long long>(attempted), static_cast<unsigned long long>(slots), level == 3 ? "; further events discarded" : "");
			}
			for (auto& thread: recorder->m_threads) {
				if (thread.live.load(std::memory_order_acquire)) {
					recorder->Snapshot(thread);
				}
			}
		}
	}

	Recorder(Record* records, uint64_t every, size_t capacity): m_records(records), m_capacity(capacity), m_gpu_every(every) {
		m_records[0] = {0x315041505954594bull, {1, capacity, 0, Now(), uint64_t(getpid()), every, sizeof(Record)}};
	}

	Record* const m_records;
	const size_t m_capacity;
	const uint64_t m_gpu_every;
	std::atomic<size_t> m_registered {};
	std::atomic<uint64_t> m_next_id {1};
	std::array<ThreadState, 512> m_threads {};
};

// Read once at process initialization. Disabled producers never reach the lazy recorder guard.
inline const bool requested = [] {
	const char* opt = std::getenv("KYTY_CRITICAL_PATH");
	return opt != nullptr && std::strcmp(opt, "1") == 0;
}();

inline Recorder* Get() {
	if (!requested) {
		return nullptr;
	}
	static Recorder* const recorder = [] {
		const int saved = errno;
		auto* result = Recorder::Open();
		errno = saved;
		return result;
	}();
	return recorder;
}

inline thread_local ThreadState* current = nullptr;
inline thread_local bool in_wait = false;
// A one-translation override of the legacy span address. No wait timestamps or legacy counters.
inline thread_local uint64_t gpu_pair = 0;
// Filled at the actual CS attempt, including the successful retry's ioctl bracket.
inline thread_local uint64_t* cs_bracket = nullptr;

inline void RegisterThread(uint64_t guest, uint64_t tid, const char* name) {
	if (auto* recorder = Get()) {
		const int saved = errno;
		current = recorder->Register(guest, tid, name);
		errno = saved;
	}
}

inline void ThreadName(uint64_t guest, uint64_t tid, const char* name) {
	if (auto* recorder = Get()) {
		const int saved = errno;
		recorder->ThreadName(guest, tid, name);
		errno = saved;
	}
}

inline uint64_t GuestId() { return current == nullptr ? 0 : current->guest; }

inline void ExitThread() {
	if (current != nullptr) {
		const int saved = errno;
		current->live.store(false, std::memory_order_release);
		Get()->Snapshot(*current);
		current = nullptr;
		errno = saved;
	}
}

inline void NotePoll(Wait kind) {
	if (current != nullptr && !in_wait) {
		current->waits[static_cast<size_t>(kind)].polls.fetch_add(1, std::memory_order_relaxed);
	}
}

class WaitScope {
public:
	explicit WaitScope(Wait kind): m_state(in_wait ? nullptr : current), m_kind(static_cast<size_t>(kind)) {
		if (m_state == nullptr) {
			return;
		}
		in_wait = true;
		const int saved = errno;
		m_state->version.fetch_add(1);
		m_state->active_wall.store(Now());
		m_state->active_cpu.store(Now(CLOCK_THREAD_CPUTIME_ID));
		m_state->active.store(m_kind + 1);
		m_state->version.fetch_add(1);
		errno = saved;
	}

	void NoBlock() { m_poll = true; }

	WaitScope(const WaitScope&) = delete;
	WaitScope& operator=(const WaitScope&) = delete;
	~WaitScope() {
		if (m_state == nullptr) {
			return;
		}
		const int saved = errno;
		m_state->version.fetch_add(1);
		const uint64_t cpu = Now(CLOCK_THREAD_CPUTIME_ID);
		const uint64_t wall = Now();
		const uint64_t cpu0 = m_state->active_cpu.load();
		const uint64_t wall0 = m_state->active_wall.load();
		auto& total = m_state->waits[m_kind];
		if (wall0 != 0 && cpu0 != 0 && wall >= wall0 && cpu >= cpu0) {
			total.wall.fetch_add(wall - wall0);
			total.cpu.fetch_add(cpu - cpu0);
		}
		if (m_poll) {
			total.polls.fetch_add(1);
		} else {
			total.count.fetch_add(1);
		}
		m_state->active.store(0);
		m_state->version.fetch_add(1);
		in_wait = false;
		errno = saved;
	}

private:
	ThreadState* const m_state;
	const size_t m_kind;
	bool m_poll = false;
};

#else
class Recorder {
public:
	void Put(Event, uint64_t = 0, uint64_t = 0, uint64_t = 0, uint64_t = 0, uint64_t = 0, uint64_t = 0, uint64_t = 0) {}
	uint64_t NextId() { return 0; }
	uint64_t GpuEvery() const { return 0; }
};
inline Recorder* Get() { return nullptr; }
inline uint64_t Now() { return 0; }
inline thread_local uint64_t gpu_pair = 0;
inline uint64_t GuestId() { return 0; }
inline void RegisterThread(uint64_t, uint64_t, const char*) {}
inline void ThreadName(uint64_t, uint64_t, const char*) {}
inline void ExitThread() {}
inline void NotePoll(Wait) {}
class WaitScope {
public:
	explicit WaitScope(Wait) {}
	void NoBlock() {}
};
#endif

} // namespace Kyty::CriticalPath
