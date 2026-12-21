#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/native_gpu/nativeBlackbox.h"
#include "kernel/longWait.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

// KYTY_NATIVE_GPU_WWATCH=1 (diagnostics, off by default): who writes the label a compute queue waits for after a
// graphics release with an interrupt. Saros (ISSUES #20) stalls at a load when an ACB waits for W == 1 at X + 0x20,
// where X is a label the graphics queue sets with a RELEASE_MEM that also raises the title's interrupt (ctx 0), and
// no GPU packet writes W. When the translator meets that release shape (DATA_SEL 1, value 1, interrupt on the GPU,
// context id 0, graphics queue), W = X + 0x20 gets a hardware write breakpoint on every thread (perf, sigtrap, user
// mode only; inherited by threads created later). Recorded while a watch is set: each CPU store to W (thread, pc,
// value after it, six frame-pointer return addresses), each translated packet that writes W, each title interrupt
// Kyty delivers (registered queues, result, whether it merged into a pending event) and each graphics event a thread
// takes from its queue. A block goes to wwatch-<pid>.txt in the log directory (KYTY_NATIVE_GPU_WWATCH_FILE overrides)
// when W reaches 1, and after 5 s and 60 s while it does not, and for every watch still set when a stop path asks
// (WwatchFlush: the watchdog's stop, a stop signal, the process's exit). Two watches at a time; at most 50 arms a
// second. No allocation, lock or exec in the trap handler. Refused together with KYTY_CMD_TRAP / KYTY_CMD_PROBE (the
// same debug registers and SIGTRAP).

namespace Libs::Graphics::NativeGpu {

namespace {

constexpr uint32_t kWwSlots     = 2;
constexpr uint64_t kWwRecords   = 1u << 14u;
constexpr uint64_t kWwSigData   = 0x57575400ull;
constexpr uint64_t kWwLabelStep = 0x20;
constexpr uint32_t kWwArmsPerS  = 50;
constexpr int      kTrapPerf    = 6; // TRAP_PERF: a perf event with sigtrap (older glibc does not name it)

enum WwKind : uint32_t { WwCpuWrite = 1, WwGpuWrite = 2, WwIrq = 3, WwPick = 4 };

struct WwRecord {
	std::atomic<uint64_t> seq {0}; // the record's index + 1 once complete
	uint64_t              t    = 0;
	uint32_t              kind = 0;
	uint32_t              tid  = 0;
	uint64_t              a = 0, b = 0, c = 0, d = 0;
	uint64_t              ret[6] {};
};

struct WwSlot {
	std::atomic<uint64_t> addr {0}; // the watched W; 0: parked
	uint64_t              x         = 0;
	uint64_t              arm_t     = 0;
	uint64_t              arm_rec   = 0; // the first record index of this watch
	uint64_t              w_at_arm  = 0;
	uint64_t              x_at_arm  = 0;
	uint64_t              n         = 0;
	uint32_t              reported  = 0; // 1: the 5 s block
	std::atomic<bool>     hit_one {false}; // a CPU store left 1 in W's low dword (the trap handler)
};

alignas(64) uint64_t g_ww_park[kWwSlots * 8]; // where an idle slot's breakpoint points: nothing writes there

std::atomic<int>      g_ww_state {-1}; // -1 not read, 0 off, 1 on
std::atomic<uint32_t> g_ww_armed {0};
WwRecord*             g_ww_rec = nullptr;
std::atomic<uint64_t> g_ww_next {0};
WwSlot                g_ww_slot[kWwSlots];
std::vector<int>      g_ww_fds[kWwSlots];
std::set<int>         g_ww_tids;
bool                  g_ww_inherit = true;
struct sigaction      g_ww_prev {};
std::atomic<uint64_t> g_ww_code_lo {0};
std::atomic<uint64_t> g_ww_code_hi {0};
uint64_t              g_ww_t0 = 0;

std::mutex                                 g_ww_mutex;
std::condition_variable                    g_ww_cv;
std::vector<std::pair<uint64_t, uint64_t>> g_ww_pending; // (w, x), under g_ww_mutex
uint64_t                                   g_ww_window_s = 0;
uint32_t                                   g_ww_window_n = 0;
uint64_t                                   g_ww_arms = 0, g_ww_dup = 0, g_ww_full = 0, g_ww_limited = 0, g_ww_already = 0;
uint64_t                                   g_ww_unaligned = 0, g_ww_move_errors = 0, g_ww_blocks = 0;
constexpr uint64_t                         kWwBlocks       = 300; // full blocks; one line per watch after that
constexpr uint64_t                         kWwUnmapped     = 0xdeaddeaddeaddeadull;
FILE*                                      g_ww_out = nullptr;
// WwatchFlush's request to WwLoop, which alone writes g_ww_out: the asker only stores and polls atomics.
std::atomic<uint32_t>                      g_ww_flush_req {0};  // 1: write a block for every watch set, now
std::atomic<uint32_t>                      g_ww_flush_done {0}; // 1: blocks written, 2: thread states too
char                                       g_ww_flush_why[48] = "";

uint64_t WwNow() {
	timespec ts {};
	::clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// Through /proc/self/mem (opened at start): it reads guest memory backed by GPU buffers, which process_vm_readv
// cannot (a VM_IO / PFN mapping), and an unmapped address is an error, not a fault. Also from the trap handler.
int g_ww_mem = -1;

uint64_t WwRead(uint64_t a) {
	uint64_t v = 0;
	return g_ww_mem >= 0 && ::pread(g_ww_mem, &v, 8, static_cast<off_t>(a)) == 8 ? v : 0xdeaddeaddeaddeadull;
}

// Also from the trap handler: an index, the fields, then seq.
void WwPut(uint32_t kind, uint64_t a, uint64_t b, uint64_t c, uint64_t d, const uint64_t* ret = nullptr) {
	if (g_ww_rec == nullptr) {
		return;
	}
	const uint64_t idx = g_ww_next.fetch_add(1, std::memory_order_relaxed);
	WwRecord&      r   = g_ww_rec[idx & (kWwRecords - 1)];
	r.seq.store(0, std::memory_order_relaxed);
	std::atomic_thread_fence(std::memory_order_release);
	r.t    = WwNow();
	r.kind = kind;
	r.tid  = static_cast<uint32_t>(::syscall(SYS_gettid));
	r.a    = a;
	r.b    = b;
	r.c    = c;
	r.d    = d;
	for (uint32_t k = 0; k < 6; k++) {
		r.ret[k] = ret != nullptr ? ret[k] : 0;
	}
	r.seq.store(idx + 1, std::memory_order_release);
}

void WwTrap(int sig, siginfo_t* info, void* native_context) {
	const int saved_errno = errno;
	uint64_t  perf_data   = 0;
	if (info != nullptr && info->si_code == kTrapPerf) {
		std::memcpy(&perf_data, reinterpret_cast<const uint8_t*>(info) + 24, 8);
	}
	if (info != nullptr && info->si_code == kTrapPerf && (perf_data & ~0xffull) == kWwSigData) {
		const uint32_t s  = static_cast<uint32_t>(perf_data & 0xffu);
		auto&          g  = static_cast<ucontext_t*>(native_context)->uc_mcontext.gregs;
		// si_addr: the address of the breakpoint that fired (its bp_addr).
		const uint64_t a  = reinterpret_cast<uint64_t>(info->si_addr);
		uint64_t       ret[6] {};
		uint64_t       fp = static_cast<uint64_t>(g[REG_RBP]);
		for (uint32_t k = 0; k < 6 && fp != 0; k++) {
			ret[k]            = WwRead(fp + 8);
			const uint64_t up = WwRead(fp);
			fp                = up > fp && up - fp < (1ull << 24u) ? up : 0;
		}
		const uint64_t v = WwRead(a & ~7ull);
		const uint64_t value = (a & 4u) != 0 && v != kWwUnmapped ? v >> 32u : v;
		WwPut(WwCpuWrite, a, static_cast<uint64_t>(g[REG_RIP]), value, s, ret);
		if (s < kWwSlots && a == g_ww_slot[s].addr.load(std::memory_order_relaxed) && (value & 0xffffffffull) == 1u) {
			g_ww_slot[s].hit_one.store(true, std::memory_order_relaxed);
		}
		errno = saved_errno;
		return;
	}
	errno = saved_errno;
	if ((g_ww_prev.sa_flags & SA_SIGINFO) != 0 && g_ww_prev.sa_sigaction != nullptr) {
		g_ww_prev.sa_sigaction(sig, info, native_context);
	} else if (g_ww_prev.sa_handler == SIG_DFL) {
		// Not ours and nobody else's: what the default would have done.
		::signal(SIGTRAP, SIG_DFL);
		::raise(SIGTRAP);
	} else if (g_ww_prev.sa_handler != SIG_IGN && g_ww_prev.sa_handler != nullptr) {
		g_ww_prev.sa_handler(sig);
	}
}

perf_event_attr WwAttr(uint32_t s, uint64_t addr, bool inherit) {
	perf_event_attr a {};
	a.type           = PERF_TYPE_BREAKPOINT;
	a.size           = sizeof(a);
	a.bp_type        = HW_BREAKPOINT_W;
	a.bp_addr        = addr;
	a.bp_len         = (addr & 7u) == 0 ? HW_BREAKPOINT_LEN_8 : HW_BREAKPOINT_LEN_4; // W is dword-aligned (WwatchArm)
	a.sample_period  = 1;
	a.exclude_kernel = 1;
	a.exclude_hv     = 1;
	a.sigtrap        = 1;
	a.remove_on_exec = 1;
	a.inherit        = inherit ? 1 : 0;
	a.inherit_thread = inherit ? 1 : 0;
	a.sig_data       = kWwSigData | s;
	return a;
}

uint64_t WwParkAddr(uint32_t s) {
	return reinterpret_cast<uint64_t>(&g_ww_park[s * 8]);
}

std::vector<int> WwTasks() {
	std::vector<int> tids;
	if (DIR* d = ::opendir("/proc/self/task"); d != nullptr) {
		while (const dirent* e = ::readdir(d)) {
			if (e->d_name[0] != '.') {
				tids.push_back(std::atoi(e->d_name));
			}
		}
		::closedir(d);
	}
	return tids;
}

// Breakpoints for the threads not covered yet (all of them the first time; later only without inherit). Passes
// until one finds no new thread (a thread started during a pass, from one not covered yet, inherits nothing).
uint32_t WwOpenNew(uint32_t* failed) {
	uint32_t opened = 0;
	for (uint32_t pass = 0; pass < 5; pass++) {
	bool any = false;
	for (const int tid: WwTasks()) {
		if (g_ww_tids.count(tid) != 0) {
			continue;
		}
		g_ww_tids.insert(tid);
		any = true;
		for (uint32_t s = 0; s < kWwSlots; s++) {
			const uint64_t  at = g_ww_slot[s].addr.load() != 0 ? g_ww_slot[s].addr.load() : WwParkAddr(s);
			perf_event_attr a  = WwAttr(s, at, g_ww_inherit);
			int             fd = static_cast<int>(::syscall(SYS_perf_event_open, &a, tid, -1, -1, PERF_FLAG_FD_CLOEXEC));
			if (fd < 0 && g_ww_inherit && errno == EINVAL) {
				g_ww_inherit = false;
				a            = WwAttr(s, at, false);
				fd           = static_cast<int>(::syscall(SYS_perf_event_open, &a, tid, -1, -1, PERF_FLAG_FD_CLOEXEC));
			}
			if (fd >= 0) {
				g_ww_fds[s].push_back(fd);
				opened++;
			} else {
				(*failed)++;
			}
		}
	}
	if (!any) {
		break;
	}
	}
	return opened;
}

// Points slot `s` at `addr`: MODIFY_ATTRIBUTES on every fd (inherited copies, on the parent's child list, follow
// it). No fd is closed on an error: closing one frees the copies its thread's descendants inherited. Returns how
// many moved.
uint32_t WwMove(uint32_t s, uint64_t addr) {
	uint32_t moved = 0;
	for (const int fd: g_ww_fds[s]) {
		perf_event_attr a = WwAttr(s, addr, g_ww_inherit);
		if (::ioctl(fd, PERF_EVENT_IOC_MODIFY_ATTRIBUTES, &a) == 0) {
			moved++;
		} else {
			g_ww_move_errors++;
		}
	}
	return moved;
}

std::string WwComm(uint32_t tid) {
	char path[64];
	std::snprintf(path, sizeof(path), "/proc/self/task/%u/comm", tid);
	char  name[64] = "?";
	FILE* f        = std::fopen(path, "r");
	if (f != nullptr) {
		if (std::fgets(name, sizeof(name), f) == nullptr) {
			std::strcpy(name, "?");
		}
		std::fclose(f);
	}
	name[std::strcspn(name, "\n")] = '\0';
	return name;
}

// The title's program (CmdTrapSetCode's range), else the mapping from /proc/self/maps.
std::string WwWhere(uint64_t pc, const std::vector<std::string>& maps) {
	char buf[256];
	if (pc == 0) {
		return "-";
	}
	if (pc >= g_ww_code_lo.load() && pc < g_ww_code_hi.load()) {
		std::snprintf(buf, sizeof(buf), "title+0x%llx", static_cast<unsigned long long>(pc - g_ww_code_lo.load()));
		return buf;
	}
	for (const auto& line: maps) {
		unsigned long long lo = 0, hi = 0, off = 0;
		char               path[200] = "";
		if (std::sscanf(line.c_str(), "%llx-%llx %*s %llx %*s %*s %199s", &lo, &hi, &off, path) >= 3 && pc >= lo && pc < hi) {
			const char* base = std::strrchr(path, '/');
			std::snprintf(buf, sizeof(buf), "%s+0x%llx", path[0] == '\0' ? "anon" : (base != nullptr ? base + 1 : path),
			              pc - lo + off);
			return buf;
		}
	}
	return "?";
}

std::vector<std::string> WwMaps() {
	std::vector<std::string> maps;
	FILE*                    f = std::fopen("/proc/self/maps", "r");
	if (f != nullptr) {
		char line[512];
		while (std::fgets(line, sizeof(line), f) != nullptr) {
			maps.emplace_back(line);
		}
		std::fclose(f);
	}
	return maps;
}

const char* WwMerge(uint64_t m) {
	switch (m) {
		case 0: return "new";
		case 1: return "queued behind a pending one";
		case 2: return "merged into the pending one (count+1)";
		default: return "-";
	}
}

std::string WwProcLine(uint32_t tid, const char* name) {
	char path[64];
	std::snprintf(path, sizeof(path), "/proc/self/task/%u/%s", tid, name);
	char  line[512] = "";
	FILE* f         = std::fopen(path, "r");
	if (f != nullptr) {
		if (std::fgets(line, sizeof(line), f) == nullptr) {
			line[0] = '\0';
		}
		std::fclose(f);
	} else {
		std::snprintf(line, sizeof(line), "(%s)", std::strerror(errno));
	}
	line[std::strcspn(line, "\n")] = '\0';
	return line;
}

// At a flush: where one thread is. State and CPU ticks (stat), the kernel function it sleeps in (wchan), the system call
// it is blocked in with its user stack pointer and pc (syscall), and the words on its stack above sp that point into
// the title's code (a heuristic call chain: return addresses, but also stale words). Read from WwLoop; no ptrace.
void WwThreadState(uint32_t tid, const char* why, const std::vector<std::string>& maps) {
	const std::string stat = WwProcLine(tid, "stat");
	const char*       rp   = std::strrchr(stat.c_str(), ')');
	char              state = '?';
	unsigned long long utime = 0, stime = 0;
	if (rp != nullptr) {
		// After "pid (comm) ": state, then 10 fields, then utime and stime.
		(void)std::sscanf(rp + 1, " %c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &state, &utime, &stime);
	}
	const std::string sc = WwProcLine(tid, "syscall");
	std::fprintf(g_ww_out, "-- thread %u (%s, %s): state %c, utime %llu stime %llu ticks, wchan %s, syscall %s\n", tid,
	             WwComm(tid).c_str(), why, state, utime, stime, WwProcLine(tid, "wchan").c_str(), sc.c_str());
	// "nr a1 a2 a3 a4 a5 a6 sp pc" while blocked in a system call; "-1 sp pc" in the kernel otherwise; "running".
	unsigned long long v[9] {};
	long long          nr = 0;
	const int          got = std::sscanf(sc.c_str(), "%lld %llx %llx %llx %llx %llx %llx %llx %llx", &nr, &v[0], &v[1], &v[2], &v[3],
	                                     &v[4], &v[5], &v[6], &v[7]);
	uint64_t           sp = 0, pc = 0;
	if (got == 9) {
		sp = v[6];
		pc = v[7];
	} else if (got == 3 && nr == -1) {
		sp = v[0];
		pc = v[1];
	}
	if (sp == 0) {
		return;
	}
	std::fprintf(g_ww_out, "   user pc %s; title code words on the stack above sp 0x%llx:", WwWhere(pc, maps).c_str(),
	             static_cast<unsigned long long>(sp));
	const uint64_t lo = g_ww_code_lo.load(), hi = g_ww_code_hi.load();
	// Only up to the end of the mapping that holds sp: guest stacks lie next to each other (a PROT_NONE guard between
	// them still reads as zeros through /proc/self/mem), and words of the next thread's stack would be printed as this one's.
	uint64_t limit = 0;
	for (const auto& line: maps) {
		unsigned long long mlo = 0, mhi = 0;
		if (std::sscanf(line.c_str(), "%llx-%llx", &mlo, &mhi) == 2 && sp >= mlo && sp < mhi) {
			limit = std::min<uint64_t>(mhi - sp, 64 * 1024);
			break;
		}
	}
	uint32_t found = 0;
	uint64_t buf[512];
	for (uint64_t off = 0; off < limit && found < 24 && g_ww_mem >= 0;) {
		const size_t  want = static_cast<size_t>(std::min<uint64_t>(sizeof(buf), limit - off));
		const ssize_t n    = ::pread(g_ww_mem, buf, want, static_cast<off_t>(sp + off));
		if (n <= 0) {
			break;
		}
		for (size_t k = 0; k < static_cast<size_t>(n) / 8 && found < 24; k++) {
			if (buf[k] >= lo && buf[k] < hi && lo != 0) {
				std::fprintf(g_ww_out, " sp+0x%llx:title+0x%llx", static_cast<unsigned long long>(off + k * 8),
				             static_cast<unsigned long long>(buf[k] - lo));
				found++;
			}
		}
		off += static_cast<uint64_t>(n);
		if (static_cast<size_t>(n) < want) {
			break;
		}
	}
	std::fprintf(g_ww_out, "%s (scanned up to %llu bytes, the end of the stack mapping or 64 KiB)\n", found == 0 ? " none" : "",
	             static_cast<unsigned long long>(limit));
	std::fflush(g_ww_out);
}

void WwGuestWaits(const std::vector<std::string>& maps);

// At a flush: every thread named AgcInterruptThr, and the thread that took the last graphics event (from the records).
void WwThreadStates(const std::vector<std::string>& maps) {
	// Picks are recorded only while a watch is armed: search back to the arm of the oldest watch still set.
	uint64_t first = UINT64_MAX, arm_t = 0, arm_n = 0;
	for (uint32_t s = 0; s < kWwSlots; s++) {
		if (g_ww_slot[s].addr.load() != 0 && g_ww_slot[s].arm_rec < first) {
			first = g_ww_slot[s].arm_rec;
			arm_t = g_ww_slot[s].arm_t;
			arm_n = g_ww_slot[s].n;
		}
	}
	uint32_t       pick_tid = 0;
	uint64_t       pick_t = 0, pick_i = 0;
	const uint64_t last   = g_ww_next.load();
	for (uint64_t i = last; first != UINT64_MAX && i > first && last - i < kWwRecords; i--) {
		const WwRecord& r = g_ww_rec[(i - 1) & (kWwRecords - 1)];
		if (r.seq.load(std::memory_order_acquire) == i && r.kind == WwPick) {
			pick_tid = r.tid;
			pick_t   = r.t;
			pick_i   = i - 1;
			break;
		}
	}
	if (pick_tid != 0) {
		std::fprintf(g_ww_out, "-- last graphics event taken since the arm of watch #%llu: record %llu, +%.3f ms after the arm, tid %u\n",
		             static_cast<unsigned long long>(arm_n), static_cast<unsigned long long>(pick_i),
		             static_cast<double>(pick_t - arm_t) / 1e6, pick_tid);
	}
	bool pick_seen = false;
	for (const int tid: WwTasks()) {
		const bool is_pick = static_cast<uint32_t>(tid) == pick_tid;
		if (is_pick || WwComm(static_cast<uint32_t>(tid)) == "AgcInterruptThr") {
			WwThreadState(static_cast<uint32_t>(tid), is_pick ? "took the last graphics event" : "by name", maps);
			pick_seen = pick_seen || is_pick;
		}
	}
	if (pick_tid != 0 && !pick_seen) {
		std::fprintf(g_ww_out, "-- thread %u took the last graphics event and no longer exists\n", pick_tid);
	} else if (pick_tid == 0) {
		std::fprintf(g_ww_out, "-- no graphics event taken since the arm of watch #%llu\n", static_cast<unsigned long long>(arm_n));
	}
	std::fflush(g_ww_out);
	WwGuestWaits(maps);
}

// At a flush, after the thread states: from each thread named AgcInterruptThr, the chain of guest waits (a mutex's
// owner, then what that owner waits on, up to 8 threads, with each one's state and stack), then every guest wait now.
// From LongWait's per-thread wait table (on with the watch). Waits LongWait does not wrap are not in it.
void WwGuestWaits(const std::vector<std::string>& maps) {
	using Libs::LibKernel::WaitState;
	using Libs::LibKernel::WaitStateEntry;
	using Libs::LibKernel::WaitStateMutex;
	if (!WaitState::On()) {
		std::fprintf(g_ww_out, "-- guest waits: wait table off\n");
		return;
	}
	static WaitStateEntry e[1024]; // WwLoop only
	uint64_t              full = 0;
	const size_t          n    = WaitState::Snapshot(e, 1024, &full);
	const double          now  = WaitState::Now();
	auto find = [&](uint32_t tid) -> const WaitStateEntry* {
		for (size_t i = 0; i < n; i++) {
			if (e[i].tid == tid) {
				return &e[i];
			}
		}
		return nullptr;
	};
	// The owner of a mutex wait; `next` is the thread to follow (0: none, the owner exited, or the waiter itself).
	auto owner_text = [&](const WaitStateEntry& w, char* out, size_t size, uint64_t* next) {
		*next  = 0;
		out[0] = '\0';
		if (std::strcmp(w.v.kind, "mutex_lock") != 0) {
			return;
		}
		WaitStateMutex m;
		if (!Libs::LibKernel::WaitStateMutexOwner(w.v.object, &m)) {
			std::snprintf(out, size, ", owner not readable");
			return;
		}
		const char* note = "";
		if (m.owner == nullptr) {
			note = " (free now)";
		} else if (m.owner_tid == w.tid) {
			note = " (this thread: handed over or taken, the call has not returned)";
		} else if (m.owner_free) {
			note = " (owner's thread exited: lock abandoned)";
		} else if (m.owner_exiting) {
			note = " (owner's thread is exiting)";
		} else {
			*next = m.owner_tid;
		}
		std::snprintf(out, size, ", held by tid %llu (%s) pthread %p, count %u, %u waiter(s)%s", static_cast<unsigned long long>(m.owner_tid),
		              m.owner_tid != 0 ? WwComm(static_cast<uint32_t>(m.owner_tid)).c_str() : "-", m.owner, m.count, m.waiters, note);
	};
	for (const int t: WwTasks()) {
		if (WwComm(static_cast<uint32_t>(t)) != "AgcInterruptThr") {
			continue;
		}
		std::set<uint32_t> seen;
		uint32_t           cur = static_cast<uint32_t>(t);
		for (uint32_t hop = 0; hop < 8; hop++) {
			seen.insert(cur);
			const WaitStateEntry* w = find(cur);
			if (w == nullptr) {
				std::fprintf(g_ww_out, "-- chain %u: tid %u (%s) is in no tracked guest wait (running, or a wait LongWait does not wrap)\n", hop,
				             cur, WwComm(cur).c_str());
				if (hop > 0) {
					WwThreadState(cur, "end of the chain", maps);
				}
				break;
			}
			char     held[256];
			uint64_t next = 0;
			owner_text(*w, held, sizeof(held), &next);
			std::fprintf(g_ww_out, "-- chain %u: tid %u (%s) waits %s on %s, caller %s, for %.1f ms, detail 0x%llx%s\n", hop, cur,
			             WwComm(cur).c_str(), w->v.kind, WwWhere(reinterpret_cast<uint64_t>(w->v.object), maps).c_str(),
			             WwWhere(reinterpret_cast<uint64_t>(w->v.caller), maps).c_str(), (now - w->v.t0) * 1e3,
			             static_cast<unsigned long long>(w->v.detail), held);
			if (hop > 0) {
				WwThreadState(cur, "on the chain", maps);
			}
			if (next == 0) {
				break;
			}
			if (seen.count(static_cast<uint32_t>(next)) != 0) {
				std::fprintf(g_ww_out, "-- chain: CYCLE, tid %llu is already on the chain\n", static_cast<unsigned long long>(next));
				break;
			}
			cur = static_cast<uint32_t>(next);
		}
		std::fflush(g_ww_out);
	}
	// The guest waits first: the table is read at once, while the thread states below read /proc and the stack of each
	// thread and may not finish within the stop's 500 ms.
	std::fprintf(g_ww_out, "-- guest waits now (CLOCK_MONOTONIC %.4f; a wait began at that less its age): %zu thread(s)%s%s\n", now, n,
	             full != 0 ? " (wait table full for some threads)" : "", n > 300 ? ", the first 300 listed" : "");
	std::fflush(g_ww_out);
	for (size_t i = 0; i < n && i < 300; i++) {
		char     held[256];
		uint64_t next = 0;
		owner_text(e[i], held, sizeof(held), &next);
		std::fprintf(g_ww_out, "  tid %u (%s) %s on %s, caller %s, for %.1f ms, detail 0x%llx%s\n", e[i].tid, WwComm(e[i].tid).c_str(),
		             e[i].v.kind, WwWhere(reinterpret_cast<uint64_t>(e[i].v.object), maps).c_str(),
		             WwWhere(reinterpret_cast<uint64_t>(e[i].v.caller), maps).c_str(), (now - e[i].v.t0) * 1e3,
		             static_cast<unsigned long long>(e[i].v.detail), held);
		if ((i & 15u) == 15u) {
			std::fflush(g_ww_out);
		}
	}
	// The threads in no tracked wait (running, or blocked somewhere LongWait does not wrap: a mutex owner that does not
	// let go is among them), each with its state, system call and the title code words on its stack. At most 64; before
	// the full wait list, so they are written within the stop's wait for the flush.
	uint32_t untracked = 0, listed = 0;
	for (const int t: WwTasks()) {
		if (find(static_cast<uint32_t>(t)) != nullptr) {
			continue;
		}
		untracked++;
		if (listed < 64) {
			listed++;
			WwThreadState(static_cast<uint32_t>(t), "in no tracked guest wait", maps);
		}
	}
	std::fprintf(g_ww_out, "-- %u thread(s) in no tracked guest wait, %u listed\n", untracked, listed);
	std::fflush(g_ww_out);
	std::fflush(g_ww_out);
}

// One block: the watch, then the records from its arm up to `end_t` (CPU stores to it, packets to it, title
// interrupts, graphics events taken), then a verdict.
void WwReport(uint32_t s, const char* what, uint64_t end_t, uint64_t value) {
	const WwSlot&  w     = g_ww_slot[s];
	const uint64_t addr  = w.addr.load();
	const uint64_t first = w.arm_rec;
	const uint64_t last  = g_ww_next.load();
	const auto     maps  = WwMaps();
	const double   at_s  = static_cast<double>(w.arm_t - g_ww_t0) / 1e9;
	std::fprintf(g_ww_out, "== watch #%llu W 0x%llx (X 0x%llx) armed at +%.3f s, W 0x%llx X 0x%llx at arm: %s, W now 0x%llx\n",
	             static_cast<unsigned long long>(w.n), static_cast<unsigned long long>(addr), static_cast<unsigned long long>(w.x),
	             at_s, static_cast<unsigned long long>(w.w_at_arm), static_cast<unsigned long long>(w.x_at_arm), what,
	             static_cast<unsigned long long>(value));
	uint32_t cpu = 0, gpu = 0, irq = 0, pick = 0, shown = 0, lost = 0;
	uint32_t writer_tid = 0;
	uint64_t writer_pc  = 0;
	for (uint64_t i = first + (last - first > kWwRecords ? last - first - kWwRecords : 0); i < last; i++) {
		const WwRecord& src = g_ww_rec[i & (kWwRecords - 1)];
		if (src.seq.load(std::memory_order_acquire) != i + 1) {
			lost++;
			continue;
		}
		WwRecord r;
		r.t    = src.t;
		r.kind = src.kind;
		r.tid  = src.tid;
		r.a    = src.a;
		r.b    = src.b;
		r.c    = src.c;
		r.d    = src.d;
		std::memcpy(r.ret, src.ret, sizeof(r.ret));
		std::atomic_thread_fence(std::memory_order_acquire);
		if (src.seq.load(std::memory_order_relaxed) != i + 1) {
			lost++;
			continue;
		}
		if (r.t < w.arm_t || r.t > end_t) {
			continue;
		}
		const double dt = static_cast<double>(r.t - w.arm_t) / 1e6;
		const bool   show = shown < 120;
		switch (r.kind) {
			case WwCpuWrite:
				if (r.d != s || r.a != addr) {
					break;
				}
				cpu++;
				if ((r.c & 0xffffffffull) == 1u && writer_tid == 0) {
					writer_tid = r.tid;
					writer_pc  = r.b;
				}
				if (show) {
					std::fprintf(g_ww_out, "  cpu store  +%9.3f ms tid %u (%s) pc 0x%llx %s value after 0x%llx ret", dt, r.tid,
					             WwComm(r.tid).c_str(), static_cast<unsigned long long>(r.b), WwWhere(r.b, maps).c_str(),
					             static_cast<unsigned long long>(r.c));
					for (const uint64_t ra: r.ret) {
						if (ra != 0) {
							std::fprintf(g_ww_out, " %s", WwWhere(ra, maps).c_str());
						}
					}
					std::fprintf(g_ww_out, "\n");
					shown++;
				}
				break;
			case WwGpuWrite:
				if (addr < r.a || addr >= r.a + r.b) {
					break;
				}
				gpu++;
				if (show) {
					std::fprintf(g_ww_out, "  packet     +%9.3f ms translated on the %s queue: 0x%llx, %llu bytes, value 0x%llx (%s)\n", dt,
					             (r.d & 1u) != 0 ? "compute" : "graphics", static_cast<unsigned long long>(r.a),
					             static_cast<unsigned long long>(r.b), static_cast<unsigned long long>(r.c),
					             (r.d & 2u) != 0 ? "GPU store" : "tracker CPU store");
					shown++;
				}
				break;
			case WwIrq:
				irq++;
				if (show) {
					std::fprintf(g_ww_out, "  interrupt  +%9.3f ms event %lld ctx 0x%llx: %llu queue(s) registered, result %d, %s (tid %u %s)\n",
					             dt, static_cast<long long>(static_cast<int64_t>(r.a)), static_cast<unsigned long long>(r.b),
					             static_cast<unsigned long long>(r.c & 0xffffffffull), static_cast<int>(static_cast<int32_t>(r.c >> 32u)),
					             WwMerge(r.d), r.tid, WwComm(r.tid).c_str());
					shown++;
				}
				break;
			case WwPick:
				pick++;
				if (show) {
					std::fprintf(g_ww_out, "  taken      +%9.3f ms graphics event %llu ctx 0x%llx count %llu by tid %u (%s)\n", dt,
					             static_cast<unsigned long long>(r.a), static_cast<unsigned long long>(r.b),
					             static_cast<unsigned long long>(r.c), r.tid, WwComm(r.tid).c_str());
					shown++;
				}
				break;
			default: break;
		}
	}
	const bool met = (value & 0xffffffffull) == 1u;
	char       verdict[256];
	if (writer_tid != 0) {
		std::snprintf(verdict, sizeof(verdict), "1 written by tid %u (%s) at %s", writer_tid, WwComm(writer_tid).c_str(),
		              WwWhere(writer_pc, maps).c_str());
	} else if (met && gpu != 0) {
		std::snprintf(verdict, sizeof(verdict), "met; a translated packet targets W, no CPU store of 1 seen");
	} else if (met) {
		std::snprintf(verdict, sizeof(verdict),
		              "met without a CPU store or a packet translated after the arm (shader, kernel, DMA, or a packet translated earlier)");
	} else if (value == kWwUnmapped) {
		std::snprintf(verdict, sizeof(verdict), "W is no longer mapped");
	} else {
		std::snprintf(verdict, sizeof(verdict), "not met");
	}
	std::fprintf(g_ww_out, "  %u cpu stores, %u packets, %u title interrupts, %u graphics events taken%s; %s\n", cpu, gpu, irq, pick,
	             lost != 0 ? " (some records overwritten)" : "", verdict);
	std::fflush(g_ww_out);
	std::fprintf(stderr, "native shadow: W watch #%llu 0x%llx %s: %s\n", static_cast<unsigned long long>(w.n),
	             static_cast<unsigned long long>(addr), what, verdict);
}

void WwLoop() {
	// Enough descriptors for 2 breakpoints a thread.
	rlimit lim {};
	if (::getrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur < 65536 && lim.rlim_cur < lim.rlim_max) {
		lim.rlim_cur = std::min<rlim_t>(lim.rlim_max, 65536);
		(void)::setrlimit(RLIMIT_NOFILE, &lim);
	}
	struct sigaction sa {};
	sa.sa_sigaction = WwTrap;
	sa.sa_flags     = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&sa.sa_mask);
	(void)::sigaction(SIGTRAP, nullptr, &g_ww_prev);
	if (::sigaction(SIGTRAP, &sa, nullptr) != 0) {
		std::fprintf(stderr, "native shadow: W watch off: SIGTRAP handler not installed\n");
		g_ww_state.store(0);
		return;
	}
	uint32_t       failed = 0;
	const uint32_t opened = WwOpenNew(&failed);
	std::fprintf(g_ww_out, "W watch: %u breakpoints on %zu threads (%s), %u failed (%s)\n", opened, g_ww_tids.size(),
	             g_ww_inherit ? "new threads inherit them" : "no inherit: new threads added at each arm", failed,
	             failed != 0 ? std::strerror(errno) : "-");
	std::fflush(g_ww_out);
	std::fprintf(stderr, "native shadow: W watch: %u breakpoints on %zu threads (inherit %s), %u failed\n", opened, g_ww_tids.size(),
	             g_ww_inherit ? "yes" : "no", failed);
	if (opened == 0) {
		g_ww_state.store(0);
		return;
	}
	for (;;) {
		std::vector<std::pair<uint64_t, uint64_t>> arms;
		{
			std::unique_lock lock(g_ww_mutex);
			g_ww_cv.wait_for(lock, std::chrono::milliseconds(g_ww_armed.load() != 0 ? 1 : 100), [] { return !g_ww_pending.empty(); });
			arms.swap(g_ww_pending);
		}
		for (const auto& [wa, xa]: arms) {
			bool dup = false;
			int  free_slot = -1;
			for (uint32_t s = 0; s < kWwSlots; s++) {
				dup = dup || g_ww_slot[s].addr.load() == wa;
				if (free_slot < 0 && g_ww_slot[s].addr.load() == 0) {
					free_slot = static_cast<int>(s);
				}
			}
			if (dup) {
				g_ww_dup++;
				continue;
			}
			if (free_slot < 0) {
				g_ww_full++;
				continue;
			}
			if (!g_ww_inherit) {
				uint32_t f = 0;
				(void)WwOpenNew(&f);
			}
			const uint64_t w_now = WwRead(wa);
			if (w_now == kWwUnmapped || (w_now & 0xffffffffull) == 1u) {
				// Already 1 (or not readable): nothing to learn from this one.
				if (g_ww_already++ < 20) {
					std::fprintf(g_ww_out, "-- W 0x%llx (X 0x%llx) not armed: W is 0x%llx\n", static_cast<unsigned long long>(wa),
					             static_cast<unsigned long long>(xa), static_cast<unsigned long long>(w_now));
					std::fflush(g_ww_out);
				}
				continue;
			}
			const auto s = static_cast<uint32_t>(free_slot);
			WwSlot&    w = g_ww_slot[s];
			w.x          = xa;
			w.n          = ++g_ww_arms;
			w.reported   = 0;
			w.hit_one.store(false);
			w.arm_rec    = g_ww_next.load();
			w.arm_t      = WwNow();
			w.addr.store(wa);
			g_ww_armed.fetch_add(1);
			const uint32_t moved = WwMove(s, wa);
			w.w_at_arm           = WwRead(wa);
			w.x_at_arm           = WwRead(xa);
			std::fprintf(g_ww_out, "-- watch #%llu W 0x%llx armed on %u of %zu breakpoints in %.3f ms (W 0x%llx, X 0x%llx); so far %llu repeats, %llu with both slots busy, %llu over the rate, %llu already 1, %llu unaligned, %llu move errors\n",
			             static_cast<unsigned long long>(w.n), static_cast<unsigned long long>(wa), moved, g_ww_fds[s].size(),
			             static_cast<double>(WwNow() - w.arm_t) / 1e6, static_cast<unsigned long long>(w.w_at_arm),
			             static_cast<unsigned long long>(w.x_at_arm), static_cast<unsigned long long>(g_ww_dup),
			             static_cast<unsigned long long>(g_ww_full), static_cast<unsigned long long>(g_ww_limited),
			             static_cast<unsigned long long>(g_ww_already), static_cast<unsigned long long>(g_ww_unaligned),
			             static_cast<unsigned long long>(g_ww_move_errors));
			std::fflush(g_ww_out);
		}
		const uint64_t now   = WwNow();
		// A stop path's WwatchFlush: every watch still set gets its block now, past the block limit, or the process's
		// _exit loses the records (stl5-ww25: the watchdog stopped the title 1.6 s after the arm, before the 5 s block).
		const bool     flush = g_ww_flush_req.load(std::memory_order_acquire) != 0 && g_ww_flush_done.load(std::memory_order_relaxed) == 0;
		uint32_t       flushed = 0;
		for (uint32_t s = 0; s < kWwSlots; s++) {
			WwSlot&        w    = g_ww_slot[s];
			const uint64_t addr = w.addr.load();
			if (addr == 0) {
				continue;
			}
			const uint64_t value    = WwRead(addr);
			const bool     met      = value != kWwUnmapped && (value & 0xffffffffull) == 1u;
			const bool     finished = met || w.hit_one.load() || value == kWwUnmapped || now - w.arm_t > 60000000000ull;
			if (finished || flush || (w.reported == 0 && now - w.arm_t > 5000000000ull)) {
				if (finished) {
					// A little longer for the records of the store itself.
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
				char what[128];
				std::snprintf(what, sizeof(what), "%s%s%s%s after %.3f ms",
				              met ? "MET" : (w.hit_one.load() ? "1 STORED (since changed)" : (value == kWwUnmapped ? "UNMAPPED" : "NOT MET")),
				              flush ? " at the stop (" : "", flush ? g_ww_flush_why : "", flush ? ")" : "",
				              static_cast<double>(now - w.arm_t) / 1e6);
				if (flush) {
					flushed++;
					std::fprintf(g_ww_out, "-- flush: watch #%llu X now 0x%llx, W now 0x%llx\n", static_cast<unsigned long long>(w.n),
					             static_cast<unsigned long long>(WwRead(w.x)), static_cast<unsigned long long>(value));
				}
				if (flush || g_ww_blocks++ < kWwBlocks) {
					WwReport(s, what, WwNow(), value);
				} else {
					std::fprintf(g_ww_out, "-- watch #%llu W 0x%llx %s (block limit reached)\n", static_cast<unsigned long long>(w.n),
					             static_cast<unsigned long long>(addr), what);
					std::fflush(g_ww_out);
				}
				w.reported = 1;
				if (finished) {
					(void)WwMove(s, WwParkAddr(s));
					w.addr.store(0);
					g_ww_armed.fetch_sub(1);
				}
			}
		}
		if (flush) {
			std::fflush(g_ww_out);
			g_ww_flush_done.store(1, std::memory_order_release); // the blocks are written; the thread states follow
			WwThreadStates(WwMaps());
			std::fprintf(g_ww_out, "-- flush at the stop (%s), +%.3f s: %u watch(es) set, %llu records so far\n", g_ww_flush_why,
			             static_cast<double>(now - g_ww_t0) / 1e9, flushed, static_cast<unsigned long long>(g_ww_next.load()));
			std::fflush(g_ww_out);
			g_ww_flush_done.store(2, std::memory_order_release);
		}
	}
}

bool WwOn() {
	int st = g_ww_state.load(std::memory_order_acquire);
	if (st >= 0) {
		return st == 1;
	}
	static std::once_flag once;
	std::call_once(once, [] {
		const char* v  = std::getenv("KYTY_NATIVE_GPU_WWATCH");
		bool        on = v != nullptr && v[0] == '1' && v[1] == '\0'; // as Libs::LibKernel::WwatchEnvOn (the wait table)
		if (on && (std::getenv("KYTY_CMD_TRAP") != nullptr || std::getenv("KYTY_CMD_PROBE") != nullptr)) {
			std::fprintf(stderr, "native shadow: W watch off: KYTY_CMD_TRAP / KYTY_CMD_PROBE use the same breakpoints\n");
			on = false;
		}
		if (on) {
			std::string path;
			if (const char* f = std::getenv("KYTY_NATIVE_GPU_WWATCH_FILE"); f != nullptr && f[0] != '\0') {
				path = f;
			} else {
				const char* xdg  = std::getenv("XDG_DATA_HOME");
				const char* home = std::getenv("HOME");
				path = (xdg != nullptr && xdg[0] != '\0' ? std::string(xdg) : std::string(home != nullptr ? home : ".") + "/.local/share") +
				       "/KytyPS5-Native/logs/wwatch-" + std::to_string(::getpid()) + ".txt";
			}
			g_ww_out = std::fopen(path.c_str(), "a");
			g_ww_mem = ::open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
			if (g_ww_out != nullptr && g_ww_mem < 0) {
				std::fprintf(stderr, "native shadow: W watch off: /proc/self/mem: %s\n", std::strerror(errno));
				std::fclose(g_ww_out);
				g_ww_out = nullptr;
			}
			if (g_ww_out == nullptr) {
				std::fprintf(stderr, "native shadow: W watch off: cannot open %s\n", path.c_str());
				on = false;
			} else {
				g_ww_rec = new WwRecord[kWwRecords];
				g_ww_t0  = WwNow();
				for (uint32_t s = 0; s < kWwSlots; s++) {
					g_ww_slot[s].addr.store(0);
				}
				std::fprintf(stderr, "native shadow: W watch on (X + 0x20 after a ctx-0 graphics release with interrupt), %s\n",
				             path.c_str());
			}
		}
		g_ww_state.store(on ? 1 : 0, std::memory_order_release);
		if (on) {
			std::thread(WwLoop).detach();
		}
	});
	// KYTY_NATIVE_GPU_WWATCH_ADDR=0x...: also watch that word from the start (W itself; G69 parts hang's label).
	static std::once_flag addr_once;
	if (g_ww_state.load(std::memory_order_acquire) == 1) {
		std::call_once(addr_once, [] {
			if (const char* a = std::getenv("KYTY_NATIVE_GPU_WWATCH_ADDR"); a != nullptr && a[0] != '\0') {
				// A comma-separated list (at most the watch's slots).
				for (const char* s = a; s != nullptr && *s != '\0';) {
					char*          end = nullptr;
					const uint64_t w   = std::strtoull(s, &end, 0);
					if (w > kWwLabelStep) {
						std::fprintf(stderr, "native shadow: W watch: 0x%llx from the start (KYTY_NATIVE_GPU_WWATCH_ADDR)\n",
						             static_cast<unsigned long long>(w));
						WwatchArm(w - kWwLabelStep);
					}
					if (end == nullptr || *end != ',') {
						break;
					}
					s = end + 1;
				}
			}
		});
	}
	return g_ww_state.load(std::memory_order_acquire) == 1;
}

} // namespace

bool WwatchOn() {
	return WwOn();
}

bool WwatchArmed() {
	return g_ww_armed.load(std::memory_order_relaxed) != 0;
}

void WwatchArm(uint64_t x) {
	if (!WwOn() || x == 0) {
		return;
	}
	const uint64_t w = x + kWwLabelStep;
	{
		std::lock_guard lock(g_ww_mutex);
		if ((w & 3u) != 0) {
			g_ww_unaligned++;
			return;
		}
		for (uint32_t s = 0; s < kWwSlots; s++) {
			if (g_ww_slot[s].addr.load(std::memory_order_relaxed) == w) {
				g_ww_dup++;
				return;
			}
		}
		for (const auto& p: g_ww_pending) {
			if (p.first == w) {
				g_ww_dup++;
				return;
			}
		}
		const uint64_t  sec = WwNow() / 1000000000ull;
		if (sec != g_ww_window_s) {
			g_ww_window_s = sec;
			g_ww_window_n = 0;
		}
		if (++g_ww_window_n > kWwArmsPerS || g_ww_pending.size() >= 8) {
			g_ww_limited++;
			return;
		}
		g_ww_pending.emplace_back(w, x);
	}
	g_ww_cv.notify_one();
}

void WwatchGpuWrite(uint64_t addr, uint64_t bytes, uint64_t value, bool compute, bool gpu) {
	if (!WwatchArmed()) {
		return;
	}
	for (uint32_t s = 0; s < kWwSlots; s++) {
		const uint64_t w = g_ww_slot[s].addr.load(std::memory_order_relaxed);
		if (w != 0 && w >= addr && w < addr + bytes) {
			WwPut(WwGpuWrite, addr, bytes, value, (compute ? 1u : 0u) | (gpu ? 2u : 0u));
			return;
		}
	}
}

void WwatchIrq(int event_id, uint32_t context_id, uint32_t registrations, int result, int merge) {
	if (WwatchArmed()) {
		WwPut(WwIrq, static_cast<uint64_t>(static_cast<int64_t>(event_id)), context_id,
		      registrations | (static_cast<uint64_t>(static_cast<uint32_t>(result)) << 32u), merge < 0 ? 3u : static_cast<uint64_t>(merge));
	}
}

void WwatchPick(uint64_t ident, uint64_t data, uint32_t fflags) {
	if (WwatchArmed()) {
		WwPut(WwPick, ident, data, fflags, 0);
	}
}

void WwatchSetCode(uint64_t lo, uint64_t hi) {
	g_ww_code_lo.store(lo);
	g_ww_code_hi.store(hi);
}

// The stop paths' call (StopAndExit, DrainAndExit, ShadowStopGpu): asks WwLoop to write the block of every watch still
// set, with its records and the thread states, and waits up to 500 ms for it (every caller). Asked once per process. Only atomics, nanosleep and write(2) on
// this side, so it is safe wherever the stop paths run (the exit path can be reached from the host exception handler
// through EXIT); it takes no lock, so no lock order with Shadow's m_mutex or g_ww_mutex. Off, or no watch set: returns
// at once (every watch that ended has had its block already).
void WwatchFlush(const char* why) {
	if (g_ww_state.load(std::memory_order_acquire) != 1 || g_ww_armed.load(std::memory_order_acquire) == 0) {
		return;
	}
	// The first caller names the stop and asks; every caller (a second stop path racing the first: a signal, EXIT, the
	// submit side) waits too, so none of them releases the waits or exits while the block is being written.
	static std::atomic<bool> asked {false};
	if (!asked.exchange(true)) {
		size_t n = 0;
		for (; why != nullptr && why[n] != '\0' && n + 1 < sizeof(g_ww_flush_why); n++) {
			g_ww_flush_why[n] = why[n];
		}
		g_ww_flush_why[n] = '\0';
		g_ww_flush_req.store(1, std::memory_order_release); // no notify (not async-signal-safe): WwLoop polls every 1 ms while a watch is set
	}
	for (int k = 0; k < 500 && g_ww_flush_done.load(std::memory_order_acquire) < 2; k++) {
		const timespec ms = {0, 1000000};
		::nanosleep(&ms, nullptr);
	}
	const uint32_t done = g_ww_flush_done.load(std::memory_order_acquire);
	if (done == 0) {
		static const char kLate[] = "native shadow: W watch flush: no answer from the watch thread in 500 ms; its records are lost\n";
		(void)!::write(2, kLate, sizeof(kLate) - 1);
	} else if (done == 1) {
		static const char kPart[] = "native shadow: W watch flush: blocks written; the thread states did not finish in 500 ms\n";
		(void)!::write(2, kPart, sizeof(kPart) - 1);
	}
}

// KYTY_BLACKBOX=1's manifest (nativeBlackbox.h), read only there: nothing here runs unless the black box asks.
void WwatchCode(uint64_t* lo, uint64_t* hi) {
	*lo = g_ww_code_lo.load(std::memory_order_relaxed);
	*hi = g_ww_code_hi.load(std::memory_order_relaxed);
}

// The watches set now. W's slot address is the only field read (an atomic); X is W - kWwLabelStep. Through /proc/self/mem.
uint32_t WwatchSetWatches(uint64_t* w, uint32_t* now, bool* read_ok, uint32_t max) {
	if (g_ww_state.load(std::memory_order_acquire) != 1) {
		return 0;
	}
	uint32_t n = 0;
	for (uint32_t s = 0; s < kWwSlots && n < max; s++) {
		const uint64_t a = g_ww_slot[s].addr.load(std::memory_order_acquire);
		if (a == 0) {
			continue;
		}
		const uint64_t v = WwRead(a);
		w[n]             = a;
		now[n]           = static_cast<uint32_t>(v);
		read_ok[n]       = v != kWwUnmapped;
		n++;
	}
	return n;
}

// The record file WwOn opened (the same rule); false when the watch is off.
bool WwatchFilePath(char* out, uint32_t size) {
	if (size == 0) {
		return false;
	}
	out[0] = '\0';
	if (g_ww_state.load(std::memory_order_acquire) != 1) {
		return false;
	}
	if (const char* f = std::getenv("KYTY_NATIVE_GPU_WWATCH_FILE"); f != nullptr && f[0] != '\0') {
		std::snprintf(out, size, "%s", f);
		return true;
	}
	const char* xdg  = std::getenv("XDG_DATA_HOME");
	const char* home = std::getenv("HOME");
	if (xdg != nullptr && xdg[0] != '\0') {
		std::snprintf(out, size, "%s/KytyPS5-Native/logs/wwatch-%d.txt", xdg, static_cast<int>(::getpid()));
	} else {
		std::snprintf(out, size, "%s/.local/share/KytyPS5-Native/logs/wwatch-%d.txt", home != nullptr ? home : ".", static_cast<int>(::getpid()));
	}
	return true;
}

} // namespace Libs::Graphics::NativeGpu
