#ifndef EMULATOR_SRC_LIBS_APRCREW_H_
#define EMULATOR_SRC_LIBS_APRCREW_H_

#include "common/common.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace Libs::Apr {

// Which of the command engine's workers (libAmpr.cpp) sleep, and who is called for what. All of them used to be woken
// for every command and every piece of a read: with one read of 64 KiB at a time, that was more than half of the CPU
// cycles the read took.
//
// A worker looks at the whole engine after all it did and before it sleeps. So what a worker changed needs nobody else,
// what comes from outside needs one, and a worker that goes off with a part of the work calls as many others as there
// are parts left. Who went to sleep last is called first: what it needs is still in the CPU's caches.
//
// While a command waits for a value, one of those without work watches it: the GPU and the title's threads write such
// values without telling anybody. It is called for work only when nobody sleeps.
//
// These are the decisions only, under the engine's mutex. There are no threads in here, so that a test can go through
// every order of events (AprCrewTests.cpp).
class Roster {
public:
	static constexpr uint32_t kMax = 32;

	explicit Roster(uint32_t workers): m_workers(std::min(workers, kMax)) {}

	// A worker looks at the engine, from the first priority on.
	struct Look {
		uint32_t next    = 0; // the first priority it has not looked at
		uint32_t waiting = 0; // commands wait for values: for what kinds of them, one bit each
	};
	uint32_t Next(Look* look) {
		m_changed &= ~Bit(look->next);
		return look->next++;
	}
	// Something changed in these priorities, one bit each. Whoever says so looks at the engine next, or calls someone.
	void Changed(uint32_t priorities) { m_changed |= priorities; }

	// Calls as many as it takes for `n` to come, with those already on their way. Returns the new ones, one bit each.
	uint32_t Call(uint32_t n) {
		uint32_t who = 0;
		while (static_cast<uint32_t>(std::popcount(m_called)) < n) {
			uint32_t w = m_watcher;
			if (m_asleep_n != 0) {
				w = m_asleep[--m_asleep_n];
			} else if (w == kNobody || IsCalled(w)) {
				break; // all others are at work, and look again after it
			}
			m_called |= Bit(w);
			who |= Bit(w);
		}
		return who;
	}

	// The worker goes off without the mutex, with something it found. `pieces` are left, for anybody; `queued`: the
	// priorities that are not empty. Returns whom it calls.
	uint32_t GoOff(const Look& look, size_t pieces, uint32_t queued) {
		// Somebody has to look at the rest, and to watch. The one that watches looks at everything, but only after its
		// period: what changed does not wait for that.
		const uint32_t rest    = queued & ~(Bit(look.next) - 1u);
		const bool     another = Watched() ? (rest & m_changed) != 0 : look.waiting != 0 || rest != 0;
		const uint32_t who     = Tell(look);
		return who | Call(static_cast<uint32_t>(std::min<size_t>(pieces, kMax)) + (another ? 1u : 0u));
	}

	// The one that watches is called when it does not know yet what a command waits for. Returns its bit, or 0.
	uint32_t Tell(const Look& look) {
		if (!Watched() || IsCalled(m_watcher) || (look.waiting & ~m_watches) == 0) {
			return 0;
		}
		m_called |= Bit(m_watcher);
		return Bit(m_watcher);
	}

	// The worker found nothing to do.
	enum class Rest { LookAgain, Sleep, Watch };
	Rest Rests(uint32_t me, const Look& look, uint32_t queued) {
		if (m_changed != 0 || m_stopped) {
			return Rest::LookAgain; // the mutex was free since it looked
		}
		// The last one up does not leave anything behind that nobody works on. There should be no such thing; if there
		// is, the engine goes on after a period instead of never.
		if (!Watched() && (look.waiting != 0 || (queued != 0 && m_asleep_n + 1 >= m_workers))) {
			m_watcher = me;
			m_watches = look.waiting;
			return Rest::Watch;
		}
		m_asleep[m_asleep_n++] = static_cast<uint8_t>(me);
		return Rest::Sleep;
	}
	[[nodiscard]] bool IsCalled(uint32_t me) const { return (m_called & Bit(me)) != 0; }
	void               Up(uint32_t me) {
		m_called &= ~Bit(me);
		if (m_watcher == me) {
			m_watcher = kNobody;
		}
	}

	// Nobody sleeps any more. Returns whom to wake.
	uint32_t Stop() {
		m_stopped = true;
		return Call(kMax);
	}

	[[nodiscard]] bool     Watched() const { return m_watcher != kNobody; }
	[[nodiscard]] uint32_t Watches() const { return m_watches; } // for what kinds of values, the one that does
	[[nodiscard]] uint32_t Asleep() const { return m_asleep_n; } // without the one that watches and those called
	[[nodiscard]] uint32_t Coming() const { return static_cast<uint32_t>(std::popcount(m_called)); }

	bool operator==(const Roster&) const = default;

private:
	static constexpr uint32_t kNobody = kMax;
	static constexpr uint32_t Bit(uint32_t n) { return n < kMax ? 1u << n : 0u; }

	uint32_t                  m_workers;
	std::array<uint8_t, kMax> m_asleep {}; // the last one went to sleep last
	uint32_t                  m_asleep_n = 0;
	uint32_t                  m_called   = 0; // and not up yet, one bit each
	uint32_t                  m_watcher  = kNobody;
	uint32_t                  m_watches  = 0;
	uint32_t                  m_changed  = 0; // priorities nobody looked at since, one bit each
	bool                      m_stopped  = false;
};

// The sleep itself. All of it under the engine's mutex, except Bell::Ring, Stir and Stirs.
class Crew {
public:
	explicit Crew(uint32_t workers): m_roster(workers) {}
	KYTY_CLASS_NO_COPY(Crew);

	// Those that were called. They are woken when the mutex is free again; before, they would only wait for it.
	class Bell {
	public:
		void Ring() {
			for (; m_who != 0; m_who &= m_who - 1u) {
				m_crew->m_cv[std::countr_zero(m_who)].notify_one();
			}
		}

	private:
		friend class Crew;
		Bell(Crew* crew, uint32_t who): m_crew(crew), m_who(who) {}
		Crew*    m_crew;
		uint32_t m_who;
	};

	struct Look: Roster::Look {
		uint64_t stirs = 0; // Stirs() before it
	};
	[[nodiscard]] Look Looks() const {
		Look look;
		look.stirs = Stirs();
		return look;
	}
	uint32_t           Next(Look* look) { return m_roster.Next(look); }
	void               Changed(uint32_t priorities) { m_roster.Changed(priorities); }
	[[nodiscard]] Bell Call(uint32_t n) { return {this, m_roster.Call(n)}; }
	[[nodiscard]] Bell GoOff(const Look& look, size_t pieces, uint32_t queued) {
		return {this, m_roster.GoOff(look, pieces, queued)};
	}
	[[nodiscard]] Bell Stop() { return {this, m_roster.Stop()}; }

	// Worker `me` found nothing to do: it sleeps until it is called. The one that watches also gets up after `period`,
	// or when somebody stirs.
	void Rests(std::unique_lock<std::mutex>& lock, uint32_t me, const Look& look, uint32_t queued,
	           std::chrono::microseconds period) {
		auto& cv = m_cv[me];
		switch (m_roster.Rests(me, look, queued)) {
			case Roster::Rest::LookAgain: return;
			case Roster::Rest::Sleep:
				Bell(this, m_roster.Tell(look)).Ring();
				cv.wait(lock, [&] { return m_roster.IsCalled(me); });
				break;
			case Roster::Rest::Watch:
				m_awaited.store(look.waiting, std::memory_order_relaxed);
				m_watcher.store(&cv, std::memory_order_seq_cst);
				cv.wait_for(lock, period, [&] { return m_roster.IsCalled(me) || Stirs() != look.stirs; });
				m_watcher.store(nullptr, std::memory_order_seq_cst);
				break;
		}
		m_roster.Up(me);
	}

	// Any thread, without the mutex: values of these kinds may have changed. (The one that watches may be just about to
	// sleep and miss it; then it sees it after its period.)
	void Stir(uint32_t kinds) {
		m_stirs.fetch_add(1, std::memory_order_seq_cst);
		if (auto* const cv = m_watcher.load(std::memory_order_seq_cst);
		    cv != nullptr && (m_awaited.load(std::memory_order_relaxed) & kinds) != 0) {
			cv->notify_one();
		}
	}
	[[nodiscard]] uint64_t Stirs() const { return m_stirs.load(std::memory_order_seq_cst); }

private:
	Roster                                            m_roster;
	std::array<std::condition_variable, Roster::kMax> m_cv; // one each, for good: a bell may ring when its worker is long up
	std::atomic<std::condition_variable*>             m_watcher {nullptr};
	std::atomic<uint32_t>                             m_awaited {0}; // what the one that watches waits for
	std::atomic<uint64_t>                             m_stirs {0};
};

} // namespace Libs::Apr

#endif // EMULATOR_SRC_LIBS_APRCREW_H_
