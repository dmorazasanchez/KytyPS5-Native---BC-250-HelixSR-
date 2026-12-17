#include "graphics/native_gpu/nativeTimestampLog.h"

#include "graphics/native_gpu/gemBacking.h"
#include "kernel/memory.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sys/uio.h>
#include <unistd.h>

namespace NativeTimestampLog {
namespace {

constexpr size_t kMaxNotes = 300000;
constexpr size_t kMaxOpen  = 4096;

struct Config {
	bool        on = false;
	std::string path;
	double      start = 50;
	int         flips = 600;
};

const Config& Cfg() {
	static const Config c = [] {
		Config k;
		const char* p = std::getenv("KYTY_NATIVE_GPU_TS_LOG");
		if (p == nullptr || p[0] == 0) return k;
		auto num = [](const char* name, double def) {
			const char* v = std::getenv(name);
			return v != nullptr && v[0] != 0 ? std::strtod(v, nullptr) : def;
		};
		k.on    = true;
		k.path  = p;
		k.start = num("KYTY_NATIVE_GPU_TS_LOG_START", 50);
		k.flips = static_cast<int>(num("KYTY_NATIVE_GPU_TS_LOG_FLIPS", 600));
		if (k.flips < 1) k.flips = 1;
		if (k.flips > 6000) k.flips = 6000;
		std::fprintf(stderr, "[ts log] on: %s, start %.0f s, %d flips, values read when the tracker finishes each buffer\n",
		             k.path.c_str(), k.start, k.flips);
		return k;
	}();
	return c;
}

using Clock = std::chrono::steady_clock;

struct NoteRec {
	uint64_t addr;
	uint64_t prev;
	uint32_t flip;
	uint32_t seq;
	bool     compute;
};
struct Ready {
	uint64_t             buffer;
	uint32_t             flip_done;
	Clock::time_point    at;
	std::vector<NoteRec> notes;
};

thread_local uint64_t t_current = 0;

std::mutex                               g_mutex;
std::condition_variable                  g_cv;
std::map<uint64_t, std::vector<NoteRec>> g_open;  // buffer -> its notes, until the tracker finishes it
std::deque<Ready>                        g_ready; // finished buffers, for the worker to read
std::atomic<int>                         g_state {0}; // 0 before the window, 1 open, 2 done
std::atomic<uint64_t>                    g_next {0};
Clock::time_point                        g_t0 {};
bool                                     g_t0_set   = false;
uint32_t                                 g_flip     = 0;
size_t                                   g_noted    = 0;
size_t                                   g_untagged = 0;
size_t                                   g_dropped  = 0; // notes of open buffers dropped past kMaxOpen
FILE*                                    g_file     = nullptr;

int64_t Us(Clock::time_point t) {
	return std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
}

bool ReadGuest8(uint64_t va, uint64_t* out) {
	if (va < 0x10000 || va > 0x7fffffffffffULL || (va & 7u) != 0) return false;
	if (auto* gem = Libs::LibKernel::Memory::GetGemBacking(); gem != nullptr) {
		if (gem->ReadGuest(va, out, 8) == 8) return true;
	}
	iovec local {out, 8}, remote {reinterpret_cast<void*>(va), 8};
	return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == 8;
}

void Worker() {
	std::unique_lock lock(g_mutex);
	for (;;) {
		if (g_ready.empty()) {
			if (g_state.load() == 2) break;
			g_cv.wait_for(lock, std::chrono::milliseconds(20));
			continue;
		}
		Ready r = std::move(g_ready.front());
		g_ready.pop_front();
		lock.unlock();
		for (const auto& n: r.notes) {
			uint64_t   v  = 0;
			const bool ok = ReadGuest8(n.addr, &v);
			std::fprintf(g_file, "T,%u,%u,%llu,%u,%d,0x%llx,%lld,%llu,%llu\n", n.flip, r.flip_done,
			             static_cast<unsigned long long>(r.buffer), n.seq, n.compute ? 1 : 0,
			             static_cast<unsigned long long>(n.addr), static_cast<long long>(Us(r.at)),
			             static_cast<unsigned long long>(ok ? v : 0), static_cast<unsigned long long>(n.prev));
		}
		lock.lock();
	}
	std::fprintf(g_file, "# done: %zu notes, %zu without a buffer id, %zu dropped (open buffers over %zu), %zu buffers never finished\n",
	             g_noted, g_untagged, g_dropped, kMaxOpen, g_open.size());
	std::fclose(g_file);
	g_file = nullptr;
	std::fprintf(stderr, "[ts log] written: %zu notes, %zu without a buffer id\n", g_noted, g_untagged);
}

} // namespace

bool Active() {
	return Cfg().on && g_state.load(std::memory_order_relaxed) != 2;
}

uint64_t NewBuffer() {
	return Active() ? g_next.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
}

void SetCurrent(uint64_t buffer) {
	t_current = buffer;
}

void Note(uint64_t addr, bool compute_ring) {
	if (!Active()) return;
	const auto now  = Clock::now();
	uint64_t   prev = 0;
	if (auto* gem = Libs::LibKernel::Memory::GetGemBacking(); gem != nullptr && (addr & 7u) == 0) {
		if (gem->TryReadGuest(addr, &prev, 8) != 8) prev = 0; // never waits: the translator calls this
	}
	std::lock_guard lock(g_mutex);
	if (!g_t0_set) {
		g_t0     = now;
		g_t0_set = true;
	}
	if (g_state.load() != 1 || g_noted >= kMaxNotes) return;
	g_noted++;
	if (t_current == 0) {
		g_untagged++;
		return;
	}
	auto& v = g_open[t_current];
	v.push_back({addr, prev, g_flip, static_cast<uint32_t>(v.size()), compute_ring});
	while (g_open.size() > kMaxOpen) {
		g_dropped += g_open.begin()->second.size();
		g_open.erase(g_open.begin());
	}
}

void BufferDone(uint64_t buffer) {
	if (buffer == 0 || !Cfg().on) return;
	const auto      now = Clock::now();
	std::lock_guard lock(g_mutex);
	auto            it = g_open.find(buffer);
	if (it == g_open.end()) return;
	if (g_file != nullptr && g_state.load() != 2) {
		g_ready.push_back({buffer, g_flip, now, std::move(it->second)});
		g_cv.notify_one();
	}
	g_open.erase(it);
}

void NoteFlip() {
	if (!Active()) return;
	const auto      now = Clock::now();
	std::lock_guard lock(g_mutex);
	if (!g_t0_set) return;
	if (g_state.load() == 0) {
		if (std::chrono::duration<double>(now - g_t0).count() < Cfg().start) return;
		g_file = std::fopen(Cfg().path.c_str(), "w");
		if (g_file == nullptr) {
			std::fprintf(stderr, "[ts log] cannot open %s: off\n", Cfg().path.c_str());
			g_state.store(2);
			return;
		}
		std::fprintf(g_file, "# T,flip_noted,flip_done,buffer,seq,ring,addr,done_us,value,prev | F,flip,host_us\n");
		g_state.store(1);
		std::thread(Worker).detach();
		std::fprintf(stderr, "[ts log] window open\n");
	} else {
		g_flip++;
	}
	std::fprintf(g_file, "F,%u,%lld\n", g_flip, static_cast<long long>(Us(now)));
	if (static_cast<int>(g_flip) >= Cfg().flips) {
		g_state.store(2); // the worker writes what is ready and closes the file
		g_cv.notify_one();
	}
}

} // namespace NativeTimestampLog
