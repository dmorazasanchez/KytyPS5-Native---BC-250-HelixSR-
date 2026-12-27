// Apr::Roster and Apr::Crew (libs/aprCrew.h): who of the command engine's workers is woken for what.
//
// A small engine (Book) with priorities, reads that go side by side and ahead, commands that run one after the other, and
// waits for values, works by the rules of CommandEngine::Run (libAmpr.cpp). First every order of events of a number of
// small cases is gone through, without threads: at no point may there be something to do that nobody comes for. Then real
// threads work through random cases, and the calls are counted.
#include "libs/aprCrew.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace {

using Libs::Apr::Crew;
using Libs::Apr::Roster;
using namespace std::chrono_literals;

void Check(bool value, const char* text) {
	if (!value) {
		std::fprintf(stderr, "AprCrewTests: failed: %s\n", text);
		std::abort();
	}
}

// ---------------------------------------------------------------------------------------------------------------------
// The small engine.

struct Step {
	enum Op : uint8_t { Read, Write, Wait } op;
	uint8_t value = 0; // which one is written, or waited for: 0 to 3 by the engine's own commands, 4 to 7 by somebody outside
};
constexpr uint32_t Kind(const Step& wait) { return wait.value < 4 ? 1 : 2; }
using Program = std::vector<Step>; // up to 8 steps

constexpr uint32_t kPriorities = 3;
constexpr uint32_t kPrograms   = 3; // in one priority

// What is asked of the engine: the programs of each priority, in the order they are submitted.
struct Work {
	std::array<std::vector<Program>, kPriorities> programs;
};

// How far it is. Plain bytes: one state of many.
struct Book {
	struct Progress {
		uint8_t cursor; // the first step not done
		uint8_t issue;  // the first read not given out
		uint8_t reads;  // given out and not done, one bit a step
		uint8_t ready;  // of these, those nobody has taken yet
	};
	std::array<std::array<Progress, kPrograms>, kPriorities> at;
	std::array<uint8_t, kPriorities>                         submitted;
	std::array<uint8_t, kPriorities>                         front; // the program whose commands run
	std::array<uint8_t, kPriorities>                         busy;  // a command of it does
	uint8_t                                                  values;

	[[nodiscard]] uint32_t Queued() const {
		uint32_t q = 0;
		for (uint32_t p = 0; p < kPriorities; p++) {
			q |= front[p] != submitted[p] ? 1u << p : 0u;
		}
		return q;
	}
	[[nodiscard]] uint32_t Ready() const {
		uint32_t n = 0;
		for (const auto& queue: at) {
			for (const auto& s: queue) {
				n += static_cast<uint32_t>(std::popcount(s.ready));
			}
		}
		return n;
	}

	// The reads of program k that may start: past writes, not past a wait. True: all of them are given out.
	bool Issue(const Work& work, uint32_t p, uint32_t k) {
		const auto& steps = work.programs[p][k];
		auto&       s     = at[p][k];
		for (; s.issue < steps.size(); s.issue++) {
			const auto& step = steps[s.issue];
			if (step.op == Step::Wait && s.issue >= s.cursor) {
				return false;
			}
			if (step.op == Step::Read) {
				s.reads |= 1u << s.issue;
				s.ready |= 1u << s.issue;
			}
		}
		return true;
	}
	void IssueLater(const Work& work, uint32_t p) {
		for (uint32_t k = front[p]; k + 1 < submitted[p] && at[p][k].issue == work.programs[p][k].size(); k++) {
			if (!Issue(work, p, k + 1)) {
				return;
			}
		}
	}
	// CommandEngine::AdvanceAhead. True: there is a command to run, and it is this worker's.
	bool Advance(const Work& work, uint32_t p, uint32_t* waiting) {
		while (front[p] != submitted[p]) {
			const uint32_t k     = front[p];
			const auto&    steps = work.programs[p][k];
			auto&          s     = at[p][k];
			Issue(work, p, k);
			if (busy[p] != 0) {
				IssueLater(work, p);
				return false;
			}
			while (s.cursor < s.issue && steps[s.cursor].op == Step::Read && (s.reads & (1u << s.cursor)) == 0) {
				s.cursor++;
			}
			if (s.cursor == steps.size()) {
				front[p]++;
				continue;
			}
			const auto& step = steps[s.cursor];
			if (step.op == Step::Read) {
				IssueLater(work, p);
				return false;
			}
			if (step.op == Step::Wait) {
				if ((std::atomic_ref(values).load() & (1u << step.value)) == 0) {
					*waiting |= Kind(step);
					return false;
				}
				s.cursor++;
				s.issue = std::max(s.issue, s.cursor);
				continue;
			}
			busy[p] = 1;
			IssueLater(work, p);
			return true;
		}
		return false;
	}
	struct Piece {
		uint8_t p, k, step;
	};
	bool Take(Piece* piece) {
		for (uint8_t p = 0; p < kPriorities; p++) {
			for (uint8_t k = 0; k < kPrograms; k++) {
				if (auto& s = at[p][k]; s.ready != 0) {
					*piece = {p, k, static_cast<uint8_t>(std::countr_zero(s.ready))};
					s.ready &= s.ready - 1u;
					return true;
				}
			}
		}
		return false;
	}
	void                  PieceDone(const Piece& piece) { at[piece.p][piece.k].reads &= ~(1u << piece.step); }
	[[nodiscard]] uint8_t Writes(const Work& work, uint32_t p) const { // the value of the command that runs
		return work.programs[p][front[p]][at[p][front[p]].cursor].value;
	}
	void CommandDone(uint32_t p) {
		busy[p] = 0;
		at[p][front[p]].cursor++;
	}
};
static_assert(std::is_trivially_copyable_v<Book> && std::is_trivially_copyable_v<Roster>);

// ---------------------------------------------------------------------------------------------------------------------
// Every order of events.

constexpr uint32_t kMaxWorkers = 4;
constexpr uint32_t kOutsiders  = 3;

struct Event {
	enum Kind : uint8_t { Submit, Set, Stop } kind;
	uint8_t what = 0; // the priority, or the value
};
struct Case {
	const char*                                name;
	uint32_t                                   workers;
	Work                                       work;
	std::array<std::vector<Event>, kOutsiders> outsiders; // each does its events in order; among them, any order
	bool                                       gap = false; // the look after a command has the mutex free at its end
};

struct State {
	enum At : uint8_t { Up, Looked, Asleep, Watching, AtPiece, AtCommand, CommandRan, Gone };
	struct Worker {
		At           at;
		uint8_t      p, command, open;
		Book::Piece  piece;
		Roster::Look look;
	};
	Roster                          roster;
	Book                            book;
	std::array<Worker, kMaxWorkers> workers;
	std::array<uint8_t, kOutsiders> events;
	bool                            stopped;
};
static_assert(std::is_trivially_copyable_v<State>);

struct Seen {
	State    state;
	uint32_t from;
	uint32_t how; // the actor: a worker, or kMaxWorkers + an outsider
};

class Explorer {
public:
	explicit Explorer(const Case& c): m_case(c) {
		for (const auto& outsider: c.outsiders) {
			for (const auto& e: outsider) {
				m_outside |= e.kind == Event::Set ? 1u << e.what : 0u;
			}
		}
	}

	size_t Run() {
		State first {.roster = Roster(m_case.workers), .book = {}, .workers = {}, .events = {}, .stopped = false};
		for (uint32_t w = m_case.workers; w < kMaxWorkers; w++) {
			first.workers[w].at = State::Gone;
		}
		Add(first, 0, 0);
		for (uint32_t i = 0; i < m_all.size(); i++) {
			for (uint32_t w = 0; w < m_case.workers; w++) {
				State s = m_all[i].state;
				if (Worker(s, w)) {
					Add(s, i, w);
				}
			}
			for (uint32_t o = 0; o < kOutsiders; o++) {
				State s = m_all[i].state;
				if (Outsider(s, o)) {
					Add(s, i, kMaxWorkers + o);
				}
			}
		}
		Check(m_ends != 0, "a case ends");
		return m_all.size();
	}

private:
	void Fail(uint32_t i, const char* text) {
		std::fprintf(stderr, "AprCrewTests: case '%s': %s\n", m_case.name, text);
		std::vector<uint32_t> way;
		for (; i != 0; i = m_all[i].from) {
			way.push_back(i);
		}
		std::reverse(way.begin(), way.end());
		static const char* const kAt[] = {"up", "looked", "asleep", "watching", "at a read", "at a command", "ran a command", "gone"};
		for (uint32_t n: way) {
			const auto& s = m_all[n];
			std::fprintf(stderr, "  %s %u:", s.how < kMaxWorkers ? "worker" : "outsider", s.how % kMaxWorkers);
			for (uint32_t w = 0; w < m_case.workers; w++) {
				std::fprintf(stderr, " %s%s", kAt[s.state.workers[w].at], s.state.roster.IsCalled(w) ? "(called)" : "");
			}
			std::fprintf(stderr, " | reads left %u\n", s.state.book.Ready());
		}
		std::abort();
	}

	void Add(const State& s, uint32_t from, uint32_t how) {
		std::string key(sizeof(State), '\0');
		std::memcpy(key.data(), &s, sizeof(State));
		if (!m_index.emplace(std::move(key), static_cast<uint32_t>(m_all.size())).second) {
			return;
		}
		m_all.push_back({s, from, how});
		Judge(static_cast<uint32_t>(m_all.size() - 1));
	}

	// It has looked: it goes off with something, or it rests.
	void Goes(State& s, uint32_t w) {
		auto&      me      = s.workers[w];
		const auto look    = me.look;
		const bool command = me.command != 0;
		me                 = {.at = State::Up, .p = me.p, .command = 0, .open = 0, .piece = {}, .look = {}};
		if (command) {
			me.at = State::AtCommand;
			s.roster.GoOff(look, s.book.Ready(), s.book.Queued());
			return;
		}
		me.p = 0;
		if (s.book.Take(&me.piece)) {
			me.at = State::AtPiece;
			s.roster.GoOff(look, s.book.Ready(), s.book.Queued());
			return;
		}
		switch (s.roster.Rests(w, look, s.book.Queued())) {
			case Roster::Rest::LookAgain: Check(false, "nothing can have changed since it looked"); break;
			case Roster::Rest::Sleep:
				me.at = State::Asleep;
				s.roster.Tell(look);
				break;
			case Roster::Rest::Watch:
				me.at = State::Watching;
				Check(look.waiting != 0, "the last one up leaves nothing behind that nobody works on");
				break;
		}
	}

	// The worker's next move. False: it has none.
	bool Worker(State& s, uint32_t w) {
		auto& me = s.workers[w];
		switch (me.at) {
			case State::Up: {
				if (s.stopped) {
					me = {.at = State::Gone, .p = 0, .command = 0, .open = 0, .piece = {}, .look = {}};
					return true;
				}
				me.look    = {};
				me.command = 0;
				while (me.command == 0 && me.look.next < kPriorities) {
					const uint32_t p = s.roster.Next(&me.look);
					if (s.book.Advance(m_case.work, p, &me.look.waiting)) {
						me.command = 1;
						me.p       = static_cast<uint8_t>(p);
					}
				}
				if (me.open != 0) { // as CommandEngine::Run closes a batch of maps
					me.open = 0;
					me.at   = State::Looked;
					return true;
				}
				Goes(s, w);
				return true;
			}
			case State::Looked:
				if (me.command == 0) {
					me = {.at = State::Up, .p = 0, .command = 0, .open = 0, .piece = {}, .look = {}}; // it looks again
				} else {
					Goes(s, w);
				}
				return true;
			case State::Asleep:
				if (!s.roster.IsCalled(w)) {
					return false;
				}
				[[fallthrough]];
			case State::Watching: // called, or after its period
				s.roster.Up(w);
				me.at = State::Up;
				return true;
			case State::AtPiece:
				s.book.PieceDone(me.piece);
				s.roster.Changed(1u << me.piece.p);
				me = {.at = State::Up, .p = 0, .command = 0, .open = 0, .piece = {}, .look = {}};
				return true;
			case State::AtCommand: // without the mutex
				s.book.values |= 1u << s.book.Writes(m_case.work, me.p);
				me.at = State::CommandRan;
				return true;
			case State::CommandRan:
				s.book.CommandDone(me.p);
				s.roster.Changed((1u << kPriorities) - 1u);
				me = {.at = State::Up, .p = 0, .command = 0, .open = m_case.gap ? uint8_t {1} : uint8_t {0}, .piece = {}, .look = {}};
				return true;
			case State::Gone: return false;
		}
		return false;
	}

	bool Outsider(State& s, uint32_t o) {
		const auto& events = m_case.outsiders[o];
		if (s.events[o] == events.size()) {
			return false;
		}
		const auto e = events[s.events[o]++];
		switch (e.kind) {
			case Event::Submit:
				s.book.submitted[e.what]++;
				s.roster.Changed(1u << e.what);
				s.roster.Call(1);
				break;
			case Event::Set: s.book.values |= 1u << e.what; break;
			case Event::Stop:
				s.stopped = true;
				s.roster.Stop();
				break;
		}
		return true;
	}

	// Is there something to do that nobody comes for?
	void Judge(uint32_t i) {
		const State& s      = m_all[i].state;
		uint32_t     coming = s.roster.Coming(), up = 0, at_work = 0, ran = 0, gone = 0;
		bool         watching = false;
		for (uint32_t w = 0; w < m_case.workers; w++) {
			const auto at = s.workers[w].at;
			up += at == State::Up || at == State::Looked ? 1 : 0;
			at_work += at == State::AtPiece || at == State::AtCommand || at == State::CommandRan ? 1 : 0;
			ran += at == State::CommandRan ? 1 : 0; // what it wrote is there, and it is about to say so
			gone += at == State::Gone ? 1 : 0;
			watching = watching || (at == State::Watching && !s.roster.IsCalled(w));
		}
		if (s.stopped) {
			if (up + coming + at_work == 0) {
				gone == m_case.workers ? void(m_ends++) : Fail(i, "a worker sleeps on after the end");
			}
			return;
		}
		const uint32_t asleep = s.roster.Asleep(); // these could do something
		if (asleep != 0 && up == 0 && coming < s.book.Ready()) { // (one that is up looks, and calls others for the rest)
			Fail(i, "a read is left, one sleeps, and nobody comes for it");
		}
		if (asleep == 0 && !watching) {
			return; // all are at work, and look again after it
		}
		bool     left = false, waits = false;
		uint32_t kinds = 0;
		for (uint32_t p = 0; p < kPriorities; p++) {
			if (s.book.front[p] == s.book.submitted[p] || s.book.busy[p] != 0) {
				continue;
			}
			const auto& steps = m_case.work.programs[p][s.book.front[p]];
			const auto& at    = s.book.at[p][s.book.front[p]];
			uint32_t    c     = at.cursor;
			while (c < steps.size() && steps[c].op == Step::Read && c < at.issue && (at.reads & (1u << c)) == 0) {
				c++;
			}
			if (c == steps.size() || steps[c].op == Step::Write || (steps[c].op == Step::Read && c >= at.issue)) {
				left = true;
			} else if (steps[c].op == Step::Wait) {
				const uint32_t bit = 1u << steps[c].value;
				if ((s.book.values & bit) != 0 && (m_outside & bit) == 0) {
					left = true; // the engine wrote it itself: nobody has to find out by looking every now and then
				} else {
					waits = true;
					kinds |= Kind(steps[c]);
				}
			}
		}
		// (Those at work look when they are back. That is too late if somebody is there who could do it now.)
		if (left && up + coming + ran == 0) {
			Fail(i, "a command could run, and nobody comes for it");
		}
		if (waits && !watching && asleep != 0 && up + coming == 0) {
			Fail(i, "a command waits for a value, one sleeps, and nobody watches");
		}
		if (watching && up + coming == 0 && (kinds & ~s.roster.Watches()) != 0) {
			Fail(i, "the one that watches does not know what a command waits for");
		}
		if (up + coming + at_work == 0) {
			bool done = !waits && s.book.Ready() == 0;
			for (uint32_t o = 0; o < kOutsiders; o++) {
				done = done && s.events[o] == m_case.outsiders[o].size();
			}
			m_ends += done ? 1 : 0;
		}
	}

	const Case&                               m_case;
	std::deque<Seen>                          m_all;
	std::unordered_map<std::string, uint32_t> m_index;
	uint32_t                                  m_outside = 0; // the values somebody outside writes
	size_t                                    m_ends    = 0;
};

void TestEveryOrder() {
	constexpr Step r {Step::Read}, w0 {Step::Write, 0}, w1 {Step::Write, 1}, w2 {Step::Write, 2}, on0 {Step::Wait, 0}, on1 {Step::Wait, 1},
	    on2 {Step::Wait, 2}, out4 {Step::Wait, 4}, out5 {Step::Wait, 5};
	const auto submit = [](uint8_t p) { return Event {Event::Submit, p}; };
	const auto set    = [](uint8_t v) { return Event {Event::Set, v}; };
	const Event stop {Event::Stop};
	const std::vector<Case> cases = {
	    {"one read", 3, {{{{{r, w0}}, {}, {}}}}, {{{submit(0)}, {}, {}}}},
	    {"several reads", 3, {{{{{r, r, r, w0}}, {}, {}}}}, {{{submit(0)}, {}, {}}}},
	    {"two in one priority", 3, {{{{{r, r, w0}, {r, w1, r}}, {}, {}}}}, {{{submit(0), submit(0)}, {}, {}}}},
	    {"two priorities", 3, {{{{{r, w0}}, {{r, r, w1}}, {}}}}, {{{submit(0)}, {submit(1)}, {}}}},
	    {"one waits for the other", 3, {{{{{on0, r, w1}}, {{r, w0, r}}, {}}}}, {{{submit(0)}, {submit(1)}, {}}}},
	    {"the later one waits", 3, {{{{{r, w0, r, w1}}, {}, {{on0, r}}}}}, {{{submit(0)}, {submit(2)}, {}}}},
	    {"back and forth", 2, {{{{{r, w0, on1, r}}, {{on0, r, w1}}, {}}}}, {{{submit(0)}, {submit(1)}, {}}}},
	    {"commands only", 2, {{{{{w0, w1, w2}}, {{on0, on1}}, {{on2}}}}}, {{{submit(0)}, {submit(1), submit(2)}, {}}}},
	    {"somebody outside writes", 3, {{{{{out4, r, r}}, {{r, w1}}, {}}}}, {{{submit(0)}, {submit(1)}, {set(4)}}}},
	    {"two wait for outside", 2, {{{{{out4, r}}, {{out5, r}}, {}}}}, {{{submit(0), submit(1)}, {set(4)}, {set(5)}}}},
	    {"inside and outside", 3, {{{{{out4, w0}}, {{on0, r}}, {{on0, out5}}}}}, {{{submit(2), submit(1), submit(0)}, {set(5)}, {set(4)}}}},
	    {"one worker", 1, {{{{{r, w0, on1, r}}, {{on0, r, w1}}, {{r, out4, w0}}}}}, {{{submit(0), submit(2)}, {submit(1)}, {set(4)}}}},
	    {"the end while it works", 3, {{{{{r, r, w0}}, {{on0, r}}, {}}}}, {{{submit(0)}, {submit(1)}, {stop}}}},
	    {"the end while one waits", 2, {{{{{on0, r}}, {{r, w1}}, {}}}}, {{{submit(0)}, {submit(1)}, {stop}}}},
	};
	size_t all = 0;
	for (const auto& c: cases) {
		for (const bool gap: {false, true}) {
			Case one = c;
			one.gap  = gap;
			all += Explorer(one).Run();
		}
	}
	std::printf("every order of events of %zu cases: %zu states\n", 2 * cases.size(), all);
}

// ---------------------------------------------------------------------------------------------------------------------
// With threads.

class Engine {
public:
	Engine(uint32_t workers, std::chrono::microseconds period): m_crew(workers), m_period(period) {
		for (uint32_t i = 0; i < workers; i++) {
			m_threads.emplace_back([this, i] { Run(i); });
		}
	}
	~Engine() {
		std::unique_lock lock(m_mutex);
		m_stop    = true;
		auto bell = m_crew.Stop();
		lock.unlock();
		bell.Ring();
		for (auto& t: m_threads) {
			t.join();
		}
	}
	KYTY_CLASS_NO_COPY(Engine);

	void Begin(Work work) {
		std::scoped_lock lock(m_mutex);
		m_work = std::move(work);
		m_book = {};
	}
	void Submit(uint32_t p) {
		std::unique_lock lock(m_mutex);
		m_book.submitted[p]++;
		m_crew.Changed(1u << p);
		auto bell = m_crew.Call(1);
		lock.unlock();
		bell.Ring();
	}
	void Set(uint32_t value) { std::atomic_ref(m_book.values).fetch_or(static_cast<uint8_t>(1u << value)); }
	void Stir() { m_crew.Stir(2); }
	// All that was submitted is done. False: not within `limit`.
	bool Done(std::chrono::milliseconds limit) {
		std::unique_lock lock(m_mutex);
		return m_done.wait_for(lock, limit, [&] { return m_book.Queued() == 0; });
	}
	[[nodiscard]] uint64_t Rests() const { return m_rests.load(); }

private:
	void Run(uint32_t me) {
		std::unique_lock lock(m_mutex);
		while (!m_stop) {
			auto     look    = m_crew.Looks();
			bool     command = false;
			uint32_t p       = 0;
			while (!command && look.next < kPriorities) {
				p       = m_crew.Next(&look);
				command = m_book.Advance(m_work, p, &look.waiting);
			}
			if (m_book.Queued() == 0) {
				m_done.notify_all();
			}
			Book::Piece piece {};
			if (!command && !m_book.Take(&piece)) {
				m_rests++;
				m_crew.Rests(lock, me, look, m_book.Queued(), m_period);
				continue;
			}
			auto bell = m_crew.GoOff(look, m_book.Ready(), m_book.Queued());
			const uint32_t value = command ? m_book.Writes(m_work, p) : 0;
			lock.unlock();
			bell.Ring();
			if (command) {
				Set(value);
			}
			lock.lock();
			if (command) {
				m_book.CommandDone(p);
				m_crew.Changed((1u << kPriorities) - 1u);
			} else {
				m_book.PieceDone(piece);
				m_crew.Changed(1u << piece.p);
			}
		}
	}

	std::mutex                m_mutex;
	std::condition_variable   m_done;
	Crew                      m_crew;
	Work                      m_work;
	Book                      m_book {};
	std::chrono::microseconds m_period;
	bool                      m_stop = false;
	std::atomic<uint64_t>     m_rests {0};
	std::vector<std::thread>  m_threads;
};

// Random programs. The values 0 to 3 are written by the engine's own commands (in a priority's program before any wait of
// it, so that nobody waits for himself or in a circle), 4 to 7 by somebody outside.
void TestThreads(uint32_t workers, bool silent, std::chrono::milliseconds time) {
	// Somebody outside who says so: the period is so long that every call that gets lost would be noticed.
	const auto    period = silent ? 100us : std::chrono::microseconds(20s);
	Engine        engine(workers, period);
	std::mt19937  rng(workers * 2u + (silent ? 1u : 0u));
	const auto    until  = std::chrono::steady_clock::now() + time;
	uint64_t      rounds = 0;
	while (std::chrono::steady_clock::now() < until) {
		Work     work;
		uint32_t written = 0, outside = 0;
		for (uint32_t p = 0; p < kPriorities; p++) {
			for (uint32_t k = rng() % (kPrograms + 1); k != 0; k--) {
				Program program;
				for (uint32_t n = 1 + rng() % 7; n != 0; n--) {
					const uint32_t what = rng() % 10;
					if (what < 6) {
						program.push_back({Step::Read});
					} else if (what < 8 && p < 4) {
						// each priority writes its own value, and waits only for those of the priorities before it
						program.push_back({Step::Write, static_cast<uint8_t>(p)});
						written |= 1u << p;
					} else if (const uint32_t before = written & ((1u << p) - 1u); what == 8 && before != 0) {
						program.push_back({Step::Wait, static_cast<uint8_t>(std::countr_zero(before))});
					} else {
						const auto v = static_cast<uint8_t>(4 + rng() % 4);
						outside |= 1u << v;
						program.push_back({Step::Wait, v});
					}
				}
				work.programs[p].push_back(std::move(program));
			}
		}
		engine.Begin(work);
		std::thread other([&] {
			for (uint32_t p = kPriorities; p-- != 0;) {
				for (size_t k = 0; k < work.programs[p].size(); k++) {
					engine.Submit(p);
				}
			}
		});
		for (uint32_t v = 4; v < 8; v++) {
			if ((outside & (1u << v)) != 0) {
				engine.Set(v);
				if (!silent) {
					engine.Stir();
				}
			}
		}
		other.join();
		bool done = false;
		for (int ms = 0; ms < 10'000 && !done; ms++) {
			done = engine.Done(1ms);
			if (!done && !silent) {
				engine.Stir(); // one alone may come just before the one that watches sleeps
			}
		}
		Check(done, "with threads: everything gets done");
		rounds++;
	}
	std::printf("%u workers, %s: %llu rounds\n", workers, silent ? "nobody tells them" : "they are told", static_cast<unsigned long long>(rounds));
	Check(rounds > 20, "with threads: it goes on without waiting for a period");
}

// One read at a time wakes one worker, not all.
void TestCalls() {
	constexpr uint32_t kRounds = 2000;
	Engine             engine(8, 20s);
	Work               work;
	work.programs[0] = {{{Step::Read}, {Step::Write, 0}}};
	std::this_thread::sleep_for(20ms); // they sleep
	const uint64_t before = engine.Rests();
	for (uint32_t i = 0; i < kRounds; i++) {
		engine.Begin(work);
		engine.Submit(0);
		Check(engine.Done(10s), "one read gets done");
	}
	std::this_thread::sleep_for(20ms);
	const uint64_t rests = engine.Rests() - before;
	std::printf("%u single reads: %llu times a worker went back to sleep\n", kRounds, static_cast<unsigned long long>(rests));
	Check(rests <= kRounds + kRounds / 10, "one read at a time wakes one worker");
}

// Who is called, and in which order.
void TestRoster() {
	Roster       crew(6);
	Roster::Look look;
	const auto   sleep = [&](uint32_t me, uint32_t waiting = 0) { return crew.Rests(me, {.next = 3, .waiting = waiting}, 0); };
	Check(crew.Call(3) == 0 && crew.Coming() == 0, "nobody is called while all are up");
	for (uint32_t w = 0; w < 4; w++) {
		Check(sleep(w) == Roster::Rest::Sleep, "without a wait, a worker sleeps");
	}
	Check(crew.Call(2) == 0b1100 && crew.IsCalled(3) && !crew.IsCalled(1), "the last two that went to sleep are called");
	Check(crew.Call(2) == 0 && crew.Call(3) == 0b0010, "those on their way count");
	crew.Up(3);
	Check(crew.Coming() == 2 && crew.Call(3) == 0b0001 && crew.Call(9) == 0, "one that is up does not");
	for (uint32_t w = 0; w < 3; w++) {
		crew.Up(w);
	}
	Check(sleep(0, 1) == Roster::Rest::Watch && crew.Watched(), "one watches while a command waits");
	Check(sleep(1, 4) == Roster::Rest::Sleep, "the others sleep");
	Check(crew.Call(1) == 0b0010 && crew.Call(2) == 0b0001 && crew.Call(3) == 0, "the one that watches is called last, and once");
	Check(crew.Watched() && crew.Watches() == 1, "it watches until it is up");
	crew.Up(0);
	crew.Up(1);
	Check(!crew.Watched(), "then nobody does");

	Check(sleep(0) == Roster::Rest::Sleep && sleep(1) == Roster::Rest::Sleep && sleep(2) == Roster::Rest::Sleep, "three sleep");
	look = {};
	crew.Next(&look);
	Check(crew.GoOff(look, 0, 0b001) == 0, "nothing is left: nobody is called");
	Check(crew.GoOff(look, 0, 0b010) == 0b100, "one looks at the priorities after the command");
	crew.Up(2);
	look.waiting = 2;
	Check(crew.GoOff(look, 1, 0b001) == 0b011, "one for the read, one to watch");
	crew.Up(0);
	crew.Up(1);
	Check(sleep(0) == Roster::Rest::Sleep && sleep(1, 2) == Roster::Rest::Watch, "one sleeps, one watches");
	look = {};
	crew.Next(&look);
	Check(crew.GoOff(look, 0, 0b110) == 0, "the one that watches sees to the rest");
	look.waiting = 3;
	Check(crew.Watches() == 2 && crew.GoOff(look, 0, 0b110) == 0b10 && crew.Tell(look) == 0, "it is told when a command waits for something else");
	crew.Up(1);
	Check(sleep(1, 3) == Roster::Rest::Watch && crew.GoOff(look, 0, 0b110) == 0 && crew.Tell(look) == 0, "and then it knows");
	crew.Changed(0b100);
	Check(crew.GoOff(look, 0, 0b010) == 0 && crew.GoOff(look, 0, 0b110) == 0b01, "but not to what has just changed");
	crew.Up(0);
	Check(sleep(0) == Roster::Rest::LookAgain, "what changed is looked at before a worker sleeps");
	look = {};
	Check(crew.Next(&look) == 0 && crew.Next(&look) == 1 && crew.Next(&look) == 2 && sleep(0) == Roster::Rest::Sleep, "after that it sleeps");
	Check(crew.Stop() == 0b11 && sleep(3) == Roster::Rest::LookAgain, "at the end all are called and nobody sleeps");

	Roster last(2);
	Check(last.Rests(0, {.next = 3, .waiting = 0}, 0b1) == Roster::Rest::Sleep && last.Rests(1, {.next = 3, .waiting = 0}, 0b1) == Roster::Rest::Watch,
	      "the last one up does not sleep while something is queued");
	Roster most(Roster::kMax);
	for (uint32_t w = 0; w < Roster::kMax; w++) {
		most.Rests(w, {.next = 7, .waiting = 0}, 0);
	}
	Check(most.Call(40) == 0xffffffffu, "as many as there can be");
}

// The sleep: the period, a call, somebody who stirs.
void TestSleep() {
	std::mutex       mutex;
	Crew             crew(2);
	std::unique_lock lock(mutex);
	const auto       took = [&](auto&& f) {
		const auto t = std::chrono::steady_clock::now();
		f();
		return std::chrono::steady_clock::now() - t;
	};
	const auto often = [&](uint32_t kinds) { // for 100 ms
		return std::thread([&crew, kinds] {
			for (int i = 0; i < 100; i++) {
				std::this_thread::sleep_for(1ms);
				crew.Stir(kinds);
			}
		});
	};
	auto look    = crew.Looks();
	look.waiting = 5;
	Check(took([&] { crew.Rests(lock, 0, look, 1, 20ms); }) >= 20ms, "the one that watches gets up after the period");
	crew.Stir(4);
	Check(took([&] { crew.Rests(lock, 0, look, 1, 10s); }) < 5s, "it does not sleep on a stir since it looked");
	for (const uint32_t kinds: {4u, 3u}) {
		look         = crew.Looks();
		look.waiting = 5;
		auto stirs   = often(kinds);
		Check(took([&] { crew.Rests(lock, 0, look, 1, 10s); }) < 5s, "a stir wakes it");
		stirs.join();
	}
	look         = crew.Looks();
	look.waiting = 5;
	auto stirs   = often(2);
	Check(took([&] { crew.Rests(lock, 0, look, 1, 80ms); }) >= 80ms, "not one for what it does not wait for");
	stirs.join();
	look = crew.Looks();
	std::thread calls([&] {
		std::this_thread::sleep_for(20ms);
		crew.Stir(7); // not for those that only sleep
		std::this_thread::sleep_for(20ms);
		mutex.lock();
		auto bell = crew.Call(1);
		mutex.unlock();
		bell.Ring();
	});
	Check(took([&] { crew.Rests(lock, 0, look, 0, 1us); }) >= 30ms, "a worker sleeps until it is called");
	lock.unlock();
	calls.join();
}

} // namespace

int main() {
	TestRoster();
	TestSleep();
	TestEveryOrder();
	TestCalls();
	for (const uint32_t workers: {1u, 2u, 4u, 8u}) {
		TestThreads(workers, false, 400ms);
		TestThreads(workers, true, 400ms);
	}
	std::puts("AprCrewTests passed");
	return 0;
}
