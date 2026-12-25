#ifndef EMULATOR_SRC_GRAPHICS_NATIVE_GPU_GEMBACKING_H_
#define EMULATOR_SRC_GRAPHICS_NATIVE_GPU_GEMBACKING_H_

#include "common/dipRecorder.h"
#include "common/liveFlags.h"
#include <sys/syscall.h>
#include <sys/resource.h>
#include <cstdint>

// amdgpu GEM backing for guest "physical" memory on the BC-250 native GPU backend. Only real
// Linux with the amdgpu uAPI headers has it; everywhere else this compiles to an empty header so
// the opt-in hook in src/kernel/memoryAddressSpace.inc keeps upstream behaviour unchanged.
#if defined(__linux__) && !defined(__APPLE__)
#define KYTY_GEM_BACKING_SUPPORTED 1
#else
#define KYTY_GEM_BACKING_SUPPORTED 0
#endif

#if KYTY_GEM_BACKING_SUPPORTED

#include "graphics/native_gpu/gemWinMap.h"
#include "graphics/native_gpu/gpuMappingIndex.h"
#include "graphics/native_gpu/nativePs5Regs.h"
#include "graphics/native_gpu/renderNode.h"
#include "graphics/native_gpu/vmCompletionTracker.h"
#include "graphics/native_gpu/vaJournal.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>
#include <memory>
#include <condition_variable>
#include <map>
#include <mutex>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <linux/falloc.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <drm/amdgpu_drm.h>
#include <drm/drm.h>
#include <linux/kfd_ioctl.h>

#include <cstddef>

namespace Libs::Graphics::NativeGpu {

// Backs guest direct memory so every guest direct-memory mapping is also mapped into the GPU VM
// at the same virtual address, on the APU's render node (renderNode.h), while only the memory the GPU actually
// needs is held in GPU buffers.
//
// The CPU side is a memfd, like the upstream backing: the guest views and the contiguous alias all
// map it, its pages are allocated on first touch and the kernel may swap them. A game can map far
// more direct memory than the BC-250 can keep resident (ASTRO BOT maps ~13 GiB of its 13.5 GiB
// budget and touches ~7 GiB), and GPU buffers cannot be swapped while submissions use them.
//
// The GPU side works in BlockSize() blocks of the backing. A block becomes resident when the CPU
// has written to it, which the memfd shows as data (PromoteTouched, via SEEK_DATA), or when a
// command buffer about to run references it (PromoteGuestRange: render targets, index buffers,
// pointers in shader user data, as the PM4 translator reports them). Promotion creates a cached GTT
// GEM buffer for the block, write-protects the block's views and alias slot, copies its data into
// the buffer, maps them onto the buffer with their protection restored through a dma-buf export
// (mmap through the DRM file only maps a buffer whole and from its start; a dma-buf mmap takes any
// page offset; an always-valid buffer has no dma-buf, see MapBoPiece), punches the block out of the memfd and rebinds the GPU mappings. A guest write
// during the move faults; the fault hook (WaitIfPromoting, from Memory::HandleGpuFault) waits for the
// move and retries it, so no write is lost and no read sees a stale copy. Blocks are never demoted. Resident blocks are TTM mappings (VM_PFNMAP | VM_IO): get_user_pages does not
// work on them, which only matters for process_vm_readv (Kyty uses it for crash-report stacks).
//
// GPU mappings of blocks that are not resident point at one shared dummy buffer, so an access the
// translator did not foresee reads garbage or loses its write instead of faulting: on this board a
// GPU page fault hangs the ring and can take the whole board down. DummyWritten() reports when the
// GPU wrote there. The dummy holds memory the guest has; guest addresses with nothing mapped are
// another matter: PRT mappings (AMDGPU_VM_PAGE_PRT, which read zeros and drop writes, as the PS5's
// unmapped pages of a PRT aperture do) cover the holes of the PRT apertures, the ranges unmaps leave
// behind with explicit sync, and with KYTY_NATIVE_GPU_PRT_NET the guest's GPU windows (InstallPrtNet).
//
// Simpler designs that do not work here (tools/bc250-native-probe): userptr buffers over the memfd
// cost a page-table walk of their whole size on every submission (~31 ms per frame for 13.5 GiB);
// udmabuf imports of the memfd are not snooped by the GPU, so CPU writes still in the cache stay
// invisible to it; and keeping all mapped memory in GTT buffers runs a big game out of RAM.
//
// Guest memory the GPU can touch also lives outside the direct-memory backing: flexible, program
// (code), runtime and stack ranges are committed anonymous host pages at guest VA == host VA, not
// slices of the chunks. BindExternal registers such a range's own host pages as a userptr GEM buffer
// and maps it into the same GPU VM at its guest VA, so shader code and other non-direct guest memory
// is resident on the GPU; UnbindExternal removes it. These buffers join CreatedHandles() so a
// submission lists them resident; as userptr buffers they still cost a page-table walk per submit,
// in proportion to their size.
//
// This class performs no command submission.
// KYTY_NATIVE_GPU_KFD_QUEUES=1: asynchronous compute buffers run on KFD user-mode queues (see
// nativeKfd.h). A KFD queue reaches KFD memory and, in this VM, the always-valid blocks of map
// residency; without those (partial residency, KYTY_NATIVE_GPU_ALWAYS_VALID=0) the blocks and the
// external ranges become KFD buffers.
// On by default in primary mode when KFD runs without the firmware scheduler (amdgpu.sched_policy=2,
// a stock option, which the BC-250's patched amdgpu sets too): queues then stay on their hardware
// queues, as on the PS5. Under the scheduler (the stock default) the runlist rebuilds preempt busy
// queues and the KIQ's TLB flushes hang the GPU on the BC-250. =0 turns it off, =1 on.
inline bool KfdQueuesWanted() {
	static const bool on = [] {
		if (const char* v = std::getenv("KYTY_NATIVE_GPU_KFD_QUEUES"); v != nullptr && v[0] != '\0') {
			return v[0] == '1';
		}
		const char* primary = std::getenv("KYTY_NATIVE_GPU_PRIMARY");
		if (primary == nullptr || primary[0] == '\0' || primary[0] == '0') {
			return false;
		}
		int   policy = 0;
		FILE* f      = std::fopen("/sys/module/amdgpu/parameters/sched_policy", "re");
		if (f != nullptr) {
			if (std::fscanf(f, "%d", &policy) != 1) {
				policy = 0;
			}
			std::fclose(f);
		}
		return policy == 2;
	}();
	return on;
}
// KYTY_NATIVE_GPU_PS5_REGS with "align" (in its default list): the KFD process asks the kernel for SH_MEM_CONFIG DWORD alignment on its
// own VMID (SET_MEMORY_POLICY, KFD_PROC_FLAG_BC250_ALIGN_DWORD), where the kernel has it
// (/sys/module/amdgpu/parameters/bc250_kfd_align_dword). KFD then loads it at every VMID assignment, so the
// helper writes only the gfx VMID's. Older kernels: the helper writes KFD's VMIDs after each queue is created.
// The gfx VMID: AMDGPU_VM_OP_BC250_ALIGN on the reserved VMID where the kernel has it (amdgpu keeps it across
// resets); otherwise the helper's write, which a GPU reset undoes until the next start.
inline constexpr uint32_t kKfdProcFlagAlignDword = 1u << 31u;
// The kernel has 0041's per-process alignment mode (the KFD flag and AMDGPU_VM_OP_BC250_ALIGN came with one patch).
inline bool KernelKeepsAlignDword() {
	return ::access("/sys/module/amdgpu/parameters/bc250_kfd_align_dword", F_OK) == 0;
}
inline bool KfdAlignDwordWanted() {
	static const bool on = (Ps5RegsWanted() & kPs5Align) != 0 && KernelKeepsAlignDword();
	return on;
}
// Set once SET_MEMORY_POLICY took the flag: the KFD VMID needs no SH_MEM_CONFIG write from the helper.
inline std::atomic<bool>& KfdAlignDwordByKernel() {
	static std::atomic<bool> on {false};
	return on;
}

// Diagnostic, KYTY_GEM_LOCK_STATS=1: GemBacking's m_lock with per-call-site wait and hold accounting ("[gem-lock]" every
// 5 s). The site is the function that takes the lock (GemLockSite, set just before the lock is taken). Off by default: it
// reads the clock three times a lock, and kyty-gpu-work takes the lock 100,000 times a second in PPSA07631.
struct GemLockStat {
	std::atomic<const char*> name {nullptr};
	std::atomic<uint64_t>    n {0}, wait_ns {0}, hold_ns {0}, max_wait_ns {0}, max_hold_ns {0};
};
class TimedMutex {
public:
	// Off: a plain mutex (no clock reads per lock, no "[gem-lock]" lines).
	static bool On() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_GEM_LOCK_STATS");
			return (v != nullptr && v[0] == '1') || Common::DipRecorder::On(); // (the recorder needs its times)
		}();
		return on;
	}
	void lock() {
		if (!On()) {
			m_.lock();
			return;
		}
		const uint64_t    t0     = Now();
		const char* const holder = __atomic_load_n(&m_site, __ATOMIC_RELAXED); // now, or the last one
		m_.lock();
		Acquired(t0);
		if (Common::DipRecorder::On()) [[unlikely]] {
			Common::DipRecorder::g_counters.gem_locks.fetch_add(1, std::memory_order_relaxed);
			if (m_at - t0 >= 500000) {
				Common::DipRecorder::AddEnd(Common::DipRecorder::Kind::GemWait, t0, m_at, Common::DipRecorder::Name(m_site),
				                            Common::DipRecorder::Name(holder));
			}
		}
	}
	bool try_lock() {
		if (!On()) {
			return m_.try_lock();
		}
		const uint64_t t0 = Now();
		if (!m_.try_lock()) {
			return false;
		}
		Acquired(t0);
		return true;
	}
	void unlock() {
		if (!On()) {
			m_.unlock();
			return;
		}
		const uint64_t now  = Now();
		const char*    site = m_site;
		const uint64_t held = now - m_at;
		m_.unlock();
		if (held >= 1000000 && Common::DipRecorder::On()) [[unlikely]] {
			Common::DipRecorder::AddEnd(Common::DipRecorder::Kind::GemHold, now - held, now, Common::DipRecorder::Name(site));
		}
		Stat& st = Site(site);
		st.hold_ns.fetch_add(held, std::memory_order_relaxed);
		Max(st.max_hold_ns, held);
		Report(now);
	}
	static inline thread_local const char* t_site = "?";

private:
	using Stat = GemLockStat;
	static uint64_t Now() {
		struct timespec t {};
		clock_gettime(CLOCK_MONOTONIC, &t);
		return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
	}
	static void Max(std::atomic<uint64_t>& m, uint64_t v) {
		uint64_t cur = m.load(std::memory_order_relaxed);
		while (cur < v && !m.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
		}
	}
	static Stat& Site(const char* name) {
		for (auto& st: s_stats) {
			const char* cur = st.name.load(std::memory_order_acquire);
			if (cur == name) {
				return st;
			}
			if (cur == nullptr) {
				const char* expected = nullptr;
				if (st.name.compare_exchange_strong(expected, name, std::memory_order_acq_rel) || expected == name) {
					return st;
				}
			}
		}
		return s_stats[0];
	}
	void Acquired(uint64_t t0) {
		const uint64_t now = Now();
		m_at   = now;
		__atomic_store_n(&m_site, t_site, __ATOMIC_RELAXED);
		Stat& st = Site(m_site);
		st.n.fetch_add(1, std::memory_order_relaxed);
		st.wait_ns.fetch_add(now - t0, std::memory_order_relaxed);
		Max(st.max_wait_ns, now - t0);
	}
	static void Report(uint64_t now) {
		uint64_t last = s_last.load(std::memory_order_relaxed);
		if (last == 0) {
			s_last.compare_exchange_strong(last, now);
			return;
		}
		if (now - last < 5000000000ull || !s_last.compare_exchange_strong(last, now)) {
			return;
		}
		std::string line;
		char        one[200];
		for (auto& st: s_stats) {
			const char* name = st.name.load(std::memory_order_acquire);
			const uint64_t n = st.n.exchange(0, std::memory_order_relaxed);
			const double   wa = static_cast<double>(st.wait_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
			const double   ho = static_cast<double>(st.hold_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
			const double   mw = static_cast<double>(st.max_wait_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
			const double   mh = static_cast<double>(st.max_hold_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
			if (name != nullptr && n != 0) {
				std::snprintf(one, sizeof(one), " %s=%llu/w%.1f/h%.1f/mw%.1f/mh%.1f", name, static_cast<unsigned long long>(n), wa, ho, mw, mh);
				line += one;
			}
		}
		std::fprintf(stderr, "[gem-lock] window=%.2fs (count/wait ms/hold ms/max wait/max hold)%s\n", static_cast<double>(now - last) / 1e9,
		             line.c_str());
	}
	std::mutex                         m_;
	uint64_t                           m_at   = 0;
	const char*                        m_site = "?";
	static inline GemLockStat          s_stats[64] {};
	static inline std::atomic<uint64_t> s_last {0};
};
struct GemLockSite {
	const char* prev;
	explicit GemLockSite(const char* site): prev(TimedMutex::t_site) { TimedMutex::t_site = site; }
	~GemLockSite() { TimedMutex::t_site = prev; }
};

// (bc250) GEM_VA flag of the linux-cachyos-bc250 kernel: skip this update's TLB flush (GemBacking::EndVaBatch).
inline constexpr uint32_t kBc250DeferTlbFlush = 1u << 15u;
// (bc250) Whether this thread is inside a VA batch (GemBacking::BeginVaBatch / EndVaBatch).
inline thread_local bool t_va_defer = false;

// (bc250) View pre-touch (KYTY_NATIVE_GPU_PRETOUCH=1, default off; KYTY_NATIVE_GPU_PRETOUCH_KB = step, default 64): a
// helper thread faults in each fresh buffer-backed CPU view right after it is mapped, so the guest's own threads find its
// pages present instead of taking the CPU fault themselves (a GEM fault takes the BO's reservation, which an always-valid
// BO shares with the VM root that every CS and GEM_VA holds; the guest thread then waits behind submissions). One byte per
// step goes through pwrite() into a memfd: the kernel's copy from user runs the normal fault handler, and an address that
// was unmapped or trapped again meanwhile gives EFAULT instead of a signal. GUP-based MADV_POPULATE_* refuses PFN maps.
class ViewPretouch {
public:
	static ViewPretouch* Get() {
		static ViewPretouch* p = [] () -> ViewPretouch* {
			const char* v = std::getenv("KYTY_NATIVE_GPU_PRETOUCH");
			if (v == nullptr || v[0] != '1') return nullptr;
			return new ViewPretouch;
		}();
		return p;
	}
	void Queue(uint64_t vaddr, uint64_t size) {
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_queue.size() >= 8192) {
				m_queue.erase(m_queue.begin());
				m_dropped++;
			}
			m_queue.emplace_back(vaddr, size);
		}
		m_cv.notify_one();
	}

private:
	ViewPretouch() {
		const char* kb = std::getenv("KYTY_NATIVE_GPU_PRETOUCH_KB");
		const uint64_t step_kb = kb != nullptr ? std::strtoull(kb, nullptr, 10) : 64;
		m_step = std::max<uint64_t>(4, step_kb) * 1024;
		m_fd = ::memfd_create("KytyViewPretouch", MFD_CLOEXEC);
		std::thread([this] { Run(); }).detach();
		std::fprintf(stderr, "GemBacking: view pre-touch on (step %llu KiB)\n", static_cast<unsigned long long>(m_step / 1024));
	}
	void Run() {
		pthread_setname_np(pthread_self(), "kyty-pretouch");
		uint64_t views = 0, touches = 0, faults_lost = 0;
		for (;;) {
			std::pair<uint64_t, uint64_t> job;
			{
				std::unique_lock<std::mutex> lock(m_mutex);
				m_cv.wait(lock, [&] { return !m_queue.empty(); });
				job = m_queue.front();
				m_queue.erase(m_queue.begin());
			}
			const uint64_t start = job.first & ~uint64_t {0xfff};
			const uint64_t end   = job.first + job.second;
			for (uint64_t a = start; a < end; a += m_step) {
				touches++;
				if (::pwrite(m_fd, reinterpret_cast<const void*>(a), 1, 0) != 1) {
					faults_lost++;
					break;
				}
			}
			if (++views % 50000 == 0) {
				std::fprintf(stderr, "[pretouch] views %llu, touches %llu, stopped early %llu, dropped %llu\n",
				             static_cast<unsigned long long>(views), static_cast<unsigned long long>(touches),
				             static_cast<unsigned long long>(faults_lost), static_cast<unsigned long long>(m_dropped));
			}
		}
	}
	std::mutex                                  m_mutex;
	std::condition_variable                     m_cv;
	std::vector<std::pair<uint64_t, uint64_t>>  m_queue;
	uint64_t                                    m_dropped = 0;
	uint64_t                                    m_step    = 64 * 1024;
	int                                         m_fd      = -1;
};

// Whether KFD queues hold unfinished work, for GemBacking's flush after a mapping change
// (KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP=1): with nothing queued there is no running work to reach, and the next KFD
// submission pays the flush (GemBacking::PayOwedFlush). `submitting` covers a submission under way, so a mapping
// change sees either that or the sequence it left (a mapping thread sets the owed flag before it looks here; the
// submitter raises `submitting` before it looks at the flag).
struct KfdBusySlot {
	std::atomic<const volatile uint32_t*> fence {nullptr}; // the queue's fence dword (the last sequence it finished)
	std::atomic<uint64_t>                 seq {0};         // the last sequence queued
};
struct KfdBusy {
	static constexpr int kMax = 16;
	static inline KfdBusySlot       slot[kMax];
	static inline std::atomic<int>  submitting {0};
	static inline std::atomic<bool> untracked {false}; // a queue without a slot: always busy
	static int Add(const volatile uint32_t* fence, uint64_t seq) {
		for (int i = 0; i < kMax; i++) {
			const volatile uint32_t* none = nullptr;
			if (slot[i].fence.load() == nullptr) {
				slot[i].seq.store(seq);
				if (slot[i].fence.compare_exchange_strong(none, fence)) {
					return i;
				}
			}
		}
		untracked.store(true);
		return -1;
	}
	static void Remove(int i) {
		if (i >= 0) {
			slot[i].fence.store(nullptr);
		}
	}
	static void Note(int i, uint64_t seq) {
		if (i >= 0) {
			slot[i].seq.store(seq);
		}
	}
	static bool Busy() {
		if (submitting.load() > 0 || untracked.load(std::memory_order_relaxed)) {
			return true;
		}
		for (const KfdBusySlot& q: slot) {
			const volatile uint32_t* f = q.fence.load();
			if (f != nullptr && static_cast<int32_t>(*f - static_cast<uint32_t>(q.seq.load())) < 0) {
				return true;
			}
		}
		return false;
	}
};

class GemBacking {
public:
	// Residency granularity. Listed in every submission, small blocks once cost CS time (16 MiB was
	// ~600 buffers, 1.5-2 ms per CS); always-valid blocks (map residency, the default) are listed in
	// none, so a block's size now only decides how much a partly used one wastes. ASTRO BOT in gameplay,
	// 28.10: 64 MiB 12.0 GiB resident and 0.4 GB of RAM left, 16 MiB 11.7 GiB and 1.0 GB left (map-time
	// residency reaches 11.5 GiB instead of 10.6), 3.9% late frames. KYTY_NATIVE_GPU_BLOCK_MIB: a power
	// of two from 2 to 1024, default 16; 16 to 512 divide the 13.5 GiB backing evenly.
	static uint64_t BlockSize() {
		static const uint64_t size = [] {
			const char*    v   = std::getenv("KYTY_NATIVE_GPU_BLOCK_MIB");
			const uint64_t mib = v != nullptr ? std::strtoull(v, nullptr, 0) : 16;
			return (mib >= 2 && mib <= 1024 && (mib & (mib - 1)) == 0 ? mib : 16) * 1024 * 1024;
		}();
		return size;
	}

	// Residency as the PS5 kernel does it (the default): a guest mapping of direct memory with GPU
	// access (or an mprotect that adds it) makes its blocks resident at once, the way the PS5 writes
	// the GPU page table entries at map time, and command buffers carry no residency work (no
	// per-draw references, no CPU-write scan before each submission) while every such block got
	// resident (MapComplete). That is within a budget: the PS5's game memory is its own, here the
	// system and Steam share it (ASTRO BOT maps 12.5 GiB of 15). A block that would leave less than
	// KYTY_NATIVE_GPU_MAP_RESERVE_MIB (default 512) of available RAM and free swap stays out (MapBudgetAllows), and from then on
	// submissions make blocks resident as they reference them, which costs the translator per-draw
	// references for the whole game. The default was 1536 until 3.11: Demon's Souls (12688 MiB with its
	// direct memory, Steam unloaded) then stopped at 12320 MiB and ran on references, its frames 18 ms
	// median and 28% over 20 ms while moving; with 512 every block is resident and the same replay holds
	// 16.6 ms, 2% over 20 ms, the system's own pages going to swap, which the budget now counts as room. KYTY_NATIVE_GPU_RESIDENCY=partial:
	// always that way.
	static bool ResidencyAtMap() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_RESIDENCY");
			return v == nullptr || std::strcmp(v, "partial") != 0;
		}();
		return on;
	}

	// Direct memory is resident from its allocation, as on the PS5, where an allocation is physical memory the GPU
	// reaches at once: sceKernelAllocateDirectMemory makes every block of it a buffer (PromoteBackingAtAlloc), with no
	// MapReserve budget, so a mapping only binds views of buffers and nothing waits for a promotion, the dummy or a
	// move (ASTRO BOT allocates 12406 MiB, Demon's Souls 12288, GT7 10562: all resident with Steam unloaded, the
	// system's own pages in swap). A block that cannot be made resident (out of RAM) ends that: the log says the game
	// runs in a non-PS5 mode, and the rest goes the map-time way. KYTY_NATIVE_GPU_RESIDENCY=map starts at map time,
	// =partial on reference only.
	static bool ResidencyAtAlloc() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_RESIDENCY");
			return v == nullptr || v[0] == '\0' || std::strcmp(v, "alloc") == 0;
		}();
		return on;
	}

	// Batch page-table update waits across multi-op mapping batches (KYTY_AMM_VA_BATCH=1; dev has it on by default, the
	// bc250 line keeps it off until measured: with KYTY_NATIVE_GPU_VA_DEFER the title's mapping calls wait for nothing
	// already, so only the calls that still wait, carves and VA_DEFER=0, would share a wait).
	static bool VaBatchSyncWanted() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_AMM_VA_BATCH");
			return v != nullptr && v[0] == '1';
		}();
		return on;
	}

	// Defers end-of-call WaitVaUpdates() inside VaSync::~VaSync() on the current thread until the
	// outermost DeferVaSync scope ends, coalescing many individual AMM/batch page-table waits into
	// a single DRM timeline syncobj wait at the highest timeline point recorded by the batch. A VaSync that finishes
	// mid-call (Finish() before more work under the lock) still settles at once. The scope's end settles after the
	// backing lock (SettleVa with locked = false): the batch's calls released it.
	class DeferVaSync {
	public:
		explicit DeferVaSync(const GemBacking* g): m_gem(VaBatchSyncWanted() ? g : nullptr) {
			if (m_gem != nullptr) {
				auto& s = DeferredVa();
				if (s.depth == 0) {
					s.gem       = m_gem;
					s.point     = 0;
					s.depth     = 1;
					s.defer_all = true;
					m_owner     = true;
				} else if (s.gem == m_gem) {
					s.depth++;
					m_nested = true;
				}
			}
		}
		~DeferVaSync() { Flush(); }
		void Flush() {
			if (m_owner) {
				auto&          s     = DeferredVa();
				const uint64_t point = s.point;
				const bool     defer = s.defer_all;
				const bool     stale = s.stale;
				s.depth              = 0;
				s.point              = 0;
				s.gem                = nullptr;
				s.stale              = false;
				m_owner              = false;
				if (point != 0) {
					m_gem->SettleVa(point, defer, false); // (after the backing lock: the batch's calls released it)
					// KYTY_GEM_PENDING_INDEX: the scope's binds go to the mapping index now that their updates landed.
					if (stale) {
						m_gem->MarkVaStale();
					}
					m_gem->PublishPendingMappings(point);
				}
			} else if (m_nested) {
				DeferredVa().depth--;
				m_nested = false;
			}
		}
		DeferVaSync(const DeferVaSync&)            = delete;
		DeferVaSync& operator=(const DeferVaSync&) = delete;

	private:
		const GemBacking* m_gem    = nullptr;
		bool              m_owner  = false;
		bool              m_nested = false;
	};

	// True once PromoteBackingAtAlloc ran out of RAM: the game no longer runs in the PS5 mode.
	[[nodiscard]] bool AllocFailed() const { return m_alloc_failed.load(std::memory_order_acquire); }

	// True while every block with GPU access was made resident at map time.
	[[nodiscard]] bool MapComplete() const { return ResidencyAtMap() && !m_map_overflow.load(std::memory_order_acquire); }

	// Allocation-time residency (ResidencyAtAlloc) for backing bytes [offset, offset + size). Returns false once a block
	// could not be made resident.
	bool PromoteBackingAtAlloc(uint64_t offset, uint64_t size) {
		if (size == 0 || !EnsureRange(offset, size) || m_alloc_failed.load(std::memory_order_acquire)) {
			return false;
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		VaSync                      va_sync(*this);
		va_sync.defer = true; // the title's map or allocation: blocks promoted to their buffers (always valid)
		for (uint64_t index = offset / BlockSize(); index <= (offset + size - 1) / BlockSize(); index++) {
			Block& block = m_blocks[index];
			if (block.resident || block.code) {
				continue;
			}
			if (!PromoteBlockUnlocked(index)) {
				m_alloc_failed.store(true, std::memory_order_release);
				m_map_overflow.store(true, std::memory_order_release);
				std::fprintf(stderr,
				             "GemBacking: NOT PS5 MODE: direct memory could not be made resident past %llu MiB (out of RAM); the "
				             "rest becomes resident at map time or on reference\n",
				             static_cast<unsigned long long>(m_resident_bytes >> 20u));
				return false;
			}
		}
		return true;
	}

	// Map-time residency for backing bytes [offset, offset + size) before their new view is bound: BindView then maps
	// the view straight onto the blocks' buffers. Bound first, the view would map the dummy and PromoteAtMap would
	// replace it; amdgpu writes the invalid entries of a replaced or cleared mapping only after the VM's running CS
	// jobs end, and every page-table update after it waits in line (GT7 loading a race: updates 50 ms and more
	// late, its compute queues read pages whose entries were not written yet). Returns how many blocks were promoted.
	uint32_t PromoteBackingAtMap(uint64_t offset, uint64_t size) {
		if (size == 0 || !EnsureRange(offset, size)) {
			return 0;
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		VaSync                      va_sync(*this);
		va_sync.defer = true; // the title's map or allocation: blocks promoted to their buffers (always valid)
		uint32_t                    promoted = 0;
		for (uint64_t index = offset / BlockSize(); index <= (offset + size - 1) / BlockSize(); index++) {
			Block& block = m_blocks[index];
			if (block.resident || block.code) {
				continue;
			}
			if (MapBudgetAllows(block.size) && PromoteBlockUnlocked(index)) {
				promoted++;
			} else if (!m_map_overflow.exchange(true, std::memory_order_acq_rel)) {
				std::fprintf(stderr,
				             "GemBacking: map-time residency stops at %llu MiB (less than %llu MiB of RAM would be left); "
				             "submissions make the rest resident as they reference it\n",
				             static_cast<unsigned long long>(m_resident_bytes >> 20u),
				             static_cast<unsigned long long>(MapReserve() >> 20u));
			}
		}
		return promoted;
	}

	// Map-time residency (see ResidencyAtMap) for guest addresses [vaddr, vaddr + size): their blocks
	// become resident while the budget allows. Returns how many blocks were promoted.
	uint32_t PromoteAtMap(uint64_t vaddr, uint64_t size) {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		VaSync                      va_sync(*this);
		va_sync.defer = true; // the title's map or allocation: blocks promoted to their buffers (always valid)
		uint32_t                    promoted = 0;
		ForEachViewOverlap(vaddr, size, [&](uint64_t, uint64_t, uint64_t backing, uint64_t len) {
			for (uint64_t index = backing / BlockSize(); index <= (backing + len - 1) / BlockSize(); index++) {
				Block& block = m_blocks[index];
				if (block.resident || block.code) {
					continue;
				}
				if (MapBudgetAllows(block.size) && PromoteBlockUnlocked(index)) {
					promoted++;
				} else if (!block.code && !m_map_overflow.exchange(true, std::memory_order_acq_rel)) {
					std::fprintf(stderr,
					             "GemBacking: map-time residency stops at %llu MiB (less than %llu MiB of RAM would be left); "
					             "submissions make the rest resident as they reference it\n",
					             static_cast<unsigned long long>(m_resident_bytes >> 20u),
					             static_cast<unsigned long long>(MapReserve() >> 20u));
				}
			}
		});
		return promoted;
	}

	// With map residency, blocks are VM_ALWAYS_VALID buffers, the way PS5 memory is always in the GPU
	// page tables: the kernel keeps them valid for every submission of this VM, so submissions list
	// none of them (a listed buffer costs the CS ioctl ~2 us; ASTRO BOT has ~800 blocks). Such a buffer
	// has no dma-buf (the kernel refuses the export) and its DRM mmap only maps it whole from its start,
	// so CPU views map it whole and mremap the piece they need into place (MapBoPiece).
	// KYTY_NATIVE_GPU_ALWAYS_VALID=0 keeps listed, exportable blocks.
	static bool AlwaysValidWanted() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_ALWAYS_VALID");
			const char* kfd = std::getenv("KYTY_NATIVE_GPU_KFD_MEMORY");
			return ResidencyAtMap() && (kfd == nullptr || kfd[0] != '1') && (v == nullptr || v[0] != '0');
		}();
		return on;
	}

	// KYTY_NATIVE_GPU_PRT_NET: which guest GPU addresses with nothing mapped read zeros and drop writes (PRT) instead of
	// faulting, which on this board halts the wave and the ring with it (InstallPrtNet). 0 "off": only the holes of the
	// PRT apertures and what unmaps leave behind, as before; 1 "ps5": the extended (AMM) window as well, where the PS5
	// drops the writes to pages a title never backs; 2 "all": the whole low window [64 KiB, 1 TiB) too, the default since
	// the board's PRT probes (tools/bc250-native-probe --danger prt-*: shader loads read 0, stores vanish, no VM fault, on
	// compute and gfx) and six titles ran with it. CP packets on a PRT address still hang their queue (prt-cp-compute).
	static int PrtNetMode() {
		static const int mode = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_PRT_NET");
			if (v == nullptr || v[0] == '\0') {
				return 2; // as the PS5: six titles ran with the whole net (2.11.2026)
			}
			if (std::strcmp(v, "all") == 0 || std::strcmp(v, "2") == 0) {
				return 2;
			}
			if (std::strcmp(v, "ps5") == 0 || std::strcmp(v, "1") == 0) {
				return 1;
			}
			return 0;
		}();
		return mode;
	}
	// KYTY_NATIVE_GPU_PRT_NET_SPLIT=0: no PRT pre-split before a bind into a net hole (PreSplitNetUnlocked); for probing only.
	static bool PrtNetSplit() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_PRT_NET_SPLIT");
			return v == nullptr || v[0] != '0';
		}();
		return on;
	}
	// KYTY_NATIVE_GPU_PRT_NET_UNSYNC: the net without explicit sync (PR 20 by ebowwa, stock Bazzite kernel: a fault about
	// every 90 s without it, none with it). Every bind over PRT then waits for every submission, but an unmapped read gives
	// zeros instead of a fault. Unset: when the kernel itself refuses AMDGPU_VM_EXPLICIT_SYNC; 1: also with
	// KYTY_NATIVE_GPU_VA_EXPLICIT=0; 0: never.
	[[nodiscard]] bool PrtNetUnsync() const {
		static const char* v = std::getenv("KYTY_NATIVE_GPU_PRT_NET_UNSYNC");
		return v != nullptr && v[0] != '\0' ? v[0] == '1' : m_va_refused;
	}
	// KYTY_NATIVE_GPU_PRT_NET_AUDIT=1: the translator logs the references it sees into the net ("reads the PRT net
	// (zeros)"), so the net does not hide translation bugs (a zero base is a translator error to fix). Log only.
	static bool PrtNetAudit() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_PRT_NET_AUDIT");
			return v != nullptr && v[0] == '1';
		}();
		return on;
	}

	// Creates the backing for `size` bytes: opens the device, creates the memfd, its contiguous
	// alias and the dummy GPU buffer. Returns nullptr on failure. No block is resident yet.
	static GemBacking* Create(uint64_t size, const char* device = RenderNode().c_str()) {
		if (size == 0) {
			return nullptr;
		}
		auto* self     = new GemBacking();
		self->m_size   = size;
		self->m_drm_fd = ::open(device, O_RDWR | O_CLOEXEC);
		if (self->m_drm_fd < 0) {
			std::fprintf(stderr, "GemBacking: open %s failed: %s\n", device, std::strerror(errno));
			delete self;
			return nullptr;
		}
		self->InitVaTimeline();
		self->m_mem_fd = ::memfd_create("KytyDirectMemoryGem", MFD_CLOEXEC);
		if (self->m_mem_fd < 0 || ::ftruncate(self->m_mem_fd, static_cast<off_t>(size)) != 0) {
			std::fprintf(stderr, "GemBacking: memfd setup failed: %s\n", std::strerror(errno));
			delete self;
			return nullptr;
		}
		void* alias = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, self->m_mem_fd, 0);
		if (alias == MAP_FAILED) {
			std::fprintf(stderr, "GemBacking: alias of %llu MiB failed: %s\n",
			             static_cast<unsigned long long>(size / (1024 * 1024)), std::strerror(errno));
			delete self;
			return nullptr;
		}
		self->m_alias = static_cast<uint8_t*>(alias);
		self->InitKfd();
		const auto count = (size + BlockSize() - 1) / BlockSize();
		self->m_blocks.resize(count);
		self->m_block_resident       = std::make_unique<std::atomic<uint8_t>[]>(count);
		self->m_block_resident_count = count;
		for (uint64_t i = 0; i < count; i++) {
			const uint64_t start    = i * BlockSize();
			self->m_blocks[i].size = (size - start < BlockSize()) ? size - start : BlockSize();
			self->m_block_resident[i].store(0, std::memory_order_relaxed);
		}
		// The dummy is a block buffer too (always valid with map residency), so that its mappings, like the blocks',
		// may go with explicit sync (VaExplicit) and submissions need not list it.
		void* dummy_cpu = MAP_FAILED;
		if (self->CreateBlockBo(BlockSize(), &self->m_dummy)) {
			dummy_cpu = self->m_dummy.dmabuf_fd >= 0
			                ? ::mmap(nullptr, BlockSize(), PROT_READ | PROT_WRITE, MAP_SHARED, self->m_dummy.dmabuf_fd, 0)
			                : ::mmap(nullptr, BlockSize(), PROT_READ | PROT_WRITE, MAP_SHARED, self->m_drm_fd,
			                         static_cast<off_t>(self->m_dummy.mmap_offset));
		}
		if (dummy_cpu == MAP_FAILED) {
			std::fprintf(stderr, "GemBacking: dummy buffer setup failed\n");
			delete self;
			return nullptr;
		}
		self->m_dummy_cpu = static_cast<uint8_t*>(dummy_cpu);
		VaJournal::NoteHandle(self->m_dummy.handle, VaJournal::cDummy);
		return self;
	}

	// The guest's GPU address windows, (start, size) each: [0] the low window, [1] the extended (AMM) window; the
	// caller passes both (no kernel headers here) and the mode picks (PrtNetMode: "ps5" the second, "all" both).
	// Called once, right after Create, before any view or external range: each window gets one REPLACE ...
	// AMDGPU_VM_PAGE_PRT, so a GPU access to a guest address nothing maps reads zeros and drops its writes instead of
	// faulting; guest mappings replace it piece by piece and their unmaps give the PRT back (UnbindView, CloseExternal,
	// SetPrtAperture). PRT is a property of each page-table entry on gfx10 (no global mode); the windows are 2 MiB
	// aligned at the top, so the kernel should write them as 1 GiB and 2 MiB entries (expected a few dozen KiB of page
	// tables; tools/bc250-native-probe --danger prt-map measures it).
	// Without explicit sync each REPLACE over PRT waits for every CS job of the VM: then only as PrtNetUnsync says.
	// Forced off, with a log line, with KFD userptr external ranges (KFD maps them with MAP, which fails over a mapping).
	// Known limits: [0, 64 KiB) cannot be covered (GEM_VA refuses VA below AMDGPU_VA_RESERVED_BOTTOM), so a null
	// pointer still faults there; addresses at or above 1 TiB outside the extended window (garbage or tagged pointers,
	// bits 47:40) are not covered: Kyty's own buffers and KFD's allocations live there, mapped with MAP, and a tagged
	// function pointer that read zeros would run zeros, a hang without a fault.
	bool InstallPrtNet(const std::array<std::pair<uint64_t, uint64_t>, 2>& windows, int mode = PrtNetMode()) {
		VaJournal::Scope va_journal_scope(VaJournal::tNet);
		if (mode <= 0) {
			return false;
		}
		const char* name = mode >= 2 ? "all" : "ps5";
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		const bool unsync = !m_va_explicit && PrtNetUnsync();
		if ((!m_va_explicit && !unsync) || m_kfd_userptr) {
			std::fprintf(stderr, "GemBacking: no PRT net (KYTY_NATIVE_GPU_PRT_NET=%s): %s\n", name,
			             !m_va_explicit ? "page-table updates sync implicitly (KYTY_NATIVE_GPU_VA_EXPLICIT=0, or blocks that are "
			                              "not always valid), so every bind over PRT would wait for every submission"
			                            : "external ranges are KFD userptr buffers, which KFD maps with MAP, and MAP fails over PRT");
			return false;
		}
		if (!m_views.empty() || !m_external.empty()) {
			std::fprintf(stderr, "GemBacking: no PRT net (KYTY_NATIVE_GPU_PRT_NET=%s): guest ranges are mapped already\n", name);
			return false;
		}
		struct timespec t0 {};
		clock_gettime(CLOCK_MONOTONIC, &t0);
		std::string where;
		for (size_t i = mode >= 2 ? 0 : 1; i < windows.size(); i++) {
			const auto [start, size] = windows[i];
			// GEM_VA refuses VA below 64 KiB and the non-canonical hole from 2^47 (it would take a sign-extended address).
			if (size == 0 || start < kNetBottom || start + size > (1ull << 47u) || start + size < start) {
				continue;
			}
			if (VaOp(AMDGPU_VA_OP_REPLACE, 0, start, 0, size, AMDGPU_VM_PAGE_PRT) != 0) {
				continue;
			}
			m_net[i] = {start, size};
			char one[96];
			std::snprintf(one, sizeof(one), "%s[0x%llx, 0x%llx)", where.empty() ? "" : " and ", static_cast<unsigned long long>(start),
			              static_cast<unsigned long long>(start + size));
			where += one;
		}
		if (where.empty()) {
			std::fprintf(stderr, "GemBacking: no PRT net (KYTY_NATIVE_GPU_PRT_NET=%s): GEM_VA refused the windows\n", name);
			return false;
		}
		if (unsync) {
			std::fprintf(stderr, "GemBacking: PRT net without explicit sync: unmapped reads do not fault, but every bind over it "
			                     "waits for every submission (KYTY_NATIVE_GPU_PRT_NET_UNSYNC=0 leaves the net out)\n");
		}
		MarkVaStale();
		const bool      landed = WaitVaUpdates(200);
		struct timespec t1 {};
		clock_gettime(CLOCK_MONOTONIC, &t1);
		const double ms = static_cast<double>(t1.tv_sec - t0.tv_sec) * 1e3 + static_cast<double>(t1.tv_nsec - t0.tv_nsec) / 1e6;
		std::fprintf(stderr,
		             "GemBacking: PRT net over %s (KYTY_NATIVE_GPU_PRT_NET=%s, %.2f ms%s): unmapped guest GPU addresses read 0 and "
		             "drop writes; KYTY_NATIVE_GPU_PRT_NET=ps5 with KYTY_NATIVE_GPU_PRT_NET_AUDIT=1 logs the translator's references "
		             "into it\n",
		             where.c_str(), name, ms, landed ? "" : ", page-table update NOT signaled");
		return true;
	}

	~GemBacking() {
		if (m_win_own != nullptr) { // every window, opened or not yet published
			m_win.store(nullptr, std::memory_order_release);
			m_win_own->Close();
			delete m_win_own;
			m_win_own = nullptr;
		}
		if (m_va2) {
			std::fprintf(stderr, "GemBacking: GEM_VA2: %llu ops in %llu ioctls\n", static_cast<unsigned long long>(m_va2_ops),
			             static_cast<unsigned long long>(m_va2_calls));
		}
		if (PrtNetOnUnlocked()) {
			std::fprintf(stderr, "GemBacking: PRT net: %llu pre-splits (%llu skipped), %llu unmaps left PRT\n",
			             static_cast<unsigned long long>(m_net_presplits.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(m_net_presplits_skipped.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(m_net_unmaps.load(std::memory_order_relaxed)));
		}
		if (m_mover.joinable()) {
			{
				std::lock_guard<std::mutex> lock(m_mover_lock);
				m_mover_stop = true;
			}
			m_mover_cv.notify_all();
			m_mover.join();
		}
		for (const auto& [vaddr, ext]: m_external) {
			CloseExternal(vaddr, ext);
		}
		if (m_alias != nullptr) {
			::munmap(m_alias, m_size);
		}
		for (auto& block: m_blocks) {
			if (block.resident) {
				CloseBo(block.bo);
			}
		}
		for (auto& [start, carve]: m_carves) {
			CloseBo(carve.bo);
		}
		if (m_dummy_cpu != nullptr) {
			::munmap(m_dummy_cpu, BlockSize());
		}
		CloseBo(m_dummy);
		for (auto& r: m_retired) {
			CloseBo(r.second);
		}
		for (auto& g: m_retired_grace) {
			CloseBo(g.bo);
		}
		CloseBo(m_tlb_bo);
		if (m_kfd_fd >= 0) {
			::close(m_kfd_fd);
		}
		if (m_mem_fd >= 0) {
			::close(m_mem_fd);
		}
		if (m_drm_fd >= 0) {
			::close(m_drm_fd);
		}
	}

	GemBacking(const GemBacking&)            = delete;
	GemBacking& operator=(const GemBacking&) = delete;

	[[nodiscard]] uint8_t* AliasBase() const { return m_alias; }

	// For the access-violation handler: true when a block is being moved into a GPU buffer (its
	// views are write-protected meanwhile), after waiting until the move is done; the faulting write
	// should then simply be retried. False, at once, otherwise. Async-signal-safe.
	// For diagnostics: true while a block is being moved.
	static bool WaitIfPromotingWouldWait() { return s_promoting.load(std::memory_order_acquire) != 0; }

	static bool WaitIfPromoting() {
		if (s_promoting.load(std::memory_order_acquire) == 0) {
			return false;
		}
		while (s_promoting.load(std::memory_order_acquire) != 0) {
			::sched_yield();
		}
		return true;
	}
	// Around a syscall that has the kernel write guest memory through pages it pinned (an O_DIRECT read,
	// KYTY_APR_DIRECT=2). Such a write does not go through the page tables, so MoveBlock's write protection neither
	// stops nor sees it: a read still running when the block's data is copied would land in the memfd pages the move
	// then drops. Enter false: a move is about to run or running, do not write that way now (a write through the page
	// tables faults and waits as usual). After a true Enter the move waits for Leave, so nothing between the two may
	// touch guest memory from user space or take a lock: only the syscall.
	static bool DirectWriteEnter() {
		s_direct_writers.fetch_add(1, std::memory_order_seq_cst);
		if (s_mover_wants.load(std::memory_order_seq_cst) != 0) {
			s_direct_writers.fetch_sub(1, std::memory_order_seq_cst);
			return false;
		}
		return true;
	}
	static void DirectWriteLeave() { s_direct_writers.fetch_sub(1, std::memory_order_seq_cst); }

	[[nodiscard]] uint64_t Size() const { return m_size; }

	// True when [offset, offset + size) lies in the backing. The alias covers all of it at all times,
	// so nothing has to be created before a range is zeroed or mapped.
	bool EnsureRange(uint64_t offset, uint64_t size) const {
		return size == 0 || (offset < m_size && size <= m_size - offset);
	}

	// Maps the backing bytes [offset, offset + size) at guest address `vaddr` with protection
	// `prot` (PROT_* flags): the memfd for blocks that are not resident, the block's dma-buf for
	// resident ones, the carve for a display buffer's bytes. On success the region is mapped at exactly
	// `vaddr` and recorded as a view, so a later promotion of its blocks can move it.
	bool MapView(uint64_t vaddr, uint64_t size, uint64_t offset, int prot) {
		if (size == 0 || !EnsureRange(offset, size)) {
			return false;
		}
		ViewPretouch* const pretouch = ViewPretouch::Get();
		std::array<std::pair<uint64_t, uint64_t>, 8> touch {};
		size_t touch_count = 0;
		GemLockSite gem_lock_site(__func__);
		std::unique_lock<TimedMutex> lock(m_lock);
		EraseMappingIndexUnlocked(GpuMappingIndex::Kind::Direct, vaddr, vaddr + size);
		// KYTY_AMM_WINMAP: pieces inside a window with its CPU side are queued window ops (no pretouch: the kernel writes
		// their page tables at the batch).
		const bool win = Win() != nullptr && Win()->CpuTouches(vaddr, size);
		if (const auto* wo = Win(); wo != nullptr) { // KYTY_AMM_STATS / KYTY_DMEM_WINMAP: where views land
			m_win_views[win ? 0 : (wo->Overlaps(vaddr, size) ? 1 : 2)].fetch_add(1, std::memory_order_relaxed);
		}
		bool ok = ForEachBackingPiece(offset, size,
		                              [&](const Bo& bo, uint64_t bo_size, uint64_t inner, bool resident, bool carved, uint64_t done, uint64_t part) {
			if (win) {
				if (!WinCpuMapPieceUnlocked(bo, bo_size, inner, resident, carved, vaddr + done, part, offset + done, prot)) {
					std::fprintf(stderr, "GemBacking: view mmap at 0x%llx (+0x%llx) outside the windows failed: %s\n",
					             static_cast<unsigned long long>(vaddr + done), static_cast<unsigned long long>(part), std::strerror(errno));
					return false;
				}
				return true;
			}
			void* const dst = reinterpret_cast<void*>(vaddr + done);
			if (pretouch != nullptr && resident && touch_count < touch.size()) {
				touch[touch_count++] = {vaddr + done, part};
			}
			const bool  mapped =
			    resident ? MapBoPiece(bo, bo_size, inner, part, prot, dst)
			             : ::mmap(dst, part, prot, MAP_SHARED | MAP_FIXED, m_mem_fd, static_cast<off_t>(offset + done)) == dst;
			if (!mapped) {
				std::fprintf(stderr, "GemBacking: view mmap at 0x%llx (+0x%llx, %s %llu) failed: %s\n",
				             static_cast<unsigned long long>(vaddr + done), static_cast<unsigned long long>(part),
				             carved ? "carve of display buffer bytes at" : "block",
				             static_cast<unsigned long long>(carved ? offset + done - inner : (offset + done) / BlockSize()), std::strerror(errno));
				return false;
			}
			return true;
		});
		if (ok) {
			EraseViewsUnlocked(vaddr, size);
			SetViewUnlocked(vaddr, View {size, offset, false});
			ReplaceMappingIndexUnlocked(GpuMappingIndex::Kind::Direct, {vaddr, vaddr + size, false, 0, offset});
		}
		if (win && !WinBatchHere()) {
			WinCpuLock cpu(*this);
			WinFlushCpuLocked();
		}
		lock.unlock();
		if (ok) {
			for (size_t i = 0; i < touch_count; i++) {
				pretouch->Queue(touch[i].first, touch[i].second);
			}
		}
		return ok;
	}

	// Maps backing bytes [offset, offset + size) into this device's GPU VM at `vaddr`, the same
	// address the CPU view uses, so guest pointers are valid on the GPU unchanged: resident blocks
	// map their buffer, the others the dummy, a display buffer's bytes their carve (plain page flags, as
	// CarveGuestRange maps them). REPLACE drops whatever was mapped there before. All guest memory is
	// mapped readable, writable and executable (shaders live in guest memory).
	// For the VA journal's fault report: what Kyty believes is at GPU address `addr`. The mapping index and the PRT
	// net need no lock; the view, its block or carve and an external range need m_lock, taken only if it frees up
	// within 20 ms (a GEM_VA can hold it while the kernel waits).
	std::string DescribeGpuPage(uint64_t addr) const {
		char        b[640];
		size_t      n = 0;
		auto        add = [&](const char* fmt, auto... a) {
            if (n < sizeof(b)) {
                const int k = std::snprintf(b + n, sizeof(b) - n, fmt, a...);
                n += k > 0 ? static_cast<size_t>(k) : 0;
            }
		};
		const auto  q = m_mapping_index.Lookup(addr);
		add("index %s [0x%llx, 0x%llx) writable %d ready %d wait-point %llu; PRT net %d", q.mapped ? (q.backed ? "direct" : "external") : "nothing",
		    static_cast<unsigned long long>(q.begin), static_cast<unsigned long long>(q.end), q.writable ? 1 : 0, q.ready ? 1 : 0,
		    static_cast<unsigned long long>(q.wait_point), InPrtNetUnlocked(addr, 1) ? 1 : 0);
		GemLockSite gem_lock_site(__func__);
		std::unique_lock<TimedMutex> lock(m_lock, std::defer_lock);
		for (int i = 0; i < 20 && !lock.try_lock(); i++) {
			struct timespec ms = {0, 1000000};
			nanosleep(&ms, nullptr);
		}
		if (!lock.owns_lock()) {
			add("%s", "; backing lock busy for 20 ms");
			return b;
		}
		add("; PRT aperture %d; va point %llu, changes %llu", InPrtApertureUnlocked(addr, 1) ? 1 : 0, static_cast<unsigned long long>(m_va_point),
		    static_cast<unsigned long long>(VaChanges()));
		auto it = m_views.upper_bound(addr);
		if (it != m_views.begin() && (--it, addr < it->first + it->second.size)) {
			const uint64_t off = it->second.offset + (addr - it->first);
			add("; view 0x%llx +0x%llx at backing 0x%llx gpu %d", static_cast<unsigned long long>(it->first),
			    static_cast<unsigned long long>(it->second.size), static_cast<unsigned long long>(it->second.offset), it->second.gpu ? 1 : 0);
			auto c = m_carves.upper_bound(off);
			if (c != m_carves.begin() && (--c, off < c->first + c->second.size)) {
				add("; carve 0x%llx +0x%llx h%u", static_cast<unsigned long long>(c->first), static_cast<unsigned long long>(c->second.size),
				    c->second.bo.handle);
			} else if (off / BlockSize() < m_blocks.size()) {
				const Block& blk = m_blocks[off / BlockSize()];
				add("; block %llu %s h%u%s", static_cast<unsigned long long>(off / BlockSize()), blk.resident ? "resident" : "NOT resident (dummy)",
				    blk.resident ? blk.bo.handle : m_dummy.handle, blk.bo.always_valid ? " always-valid" : (blk.resident ? " NOT always-valid" : ""));
			}
		} else {
			add("%s", "; no view");
		}
		auto e = m_external.upper_bound(addr);
		if (e != m_external.begin() && (--e, addr < e->second.end)) {
			add("; external 0x%llx-0x%llx h%u%s", static_cast<unsigned long long>(e->first), static_cast<unsigned long long>(e->second.end),
			    e->second.handle, e->second.writable ? " rw" : " ro");
		}
		return b;
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// (bc250) KYTY_AMM_WINMAP: direct memory in the extended (AMM) guest range through DRM_IOCTL_AMDGPU_BC250_WINMAP
	// windows (gemWinMap.h; linux-cachyos-bc250 patch 0044). On by default (unset or 1: CPU and GPU sides; 2: GPU side
	// only; 0: off), read once. A kernel without the ioctl answers QUERY with an error, "[amm-winmap] off: QUERY failed"
	// is logged and everything maps as before. With a kernel that has the ioctl, the range gets windows at startup
	// (EnableWindows, over the PROT_NONE placeholder: MAP_FIXED replaces it in one step). Then, inside a window:
	//  - a view's CPU piece of an always-valid GTT block is a queued MAP (SKIP_GPU) instead of mmap+mremap+munmap; an
	//    unmap a queued UNMAP instead of the placeholder mmap; an mprotect a queued MAP with the new protection (UNMAP for
	//    PROT_NONE; the piece table keeps what to map back);
	//  - a GEM_VA REPLACE of an always-valid buffer, REPLACE to PRT and CLEAR are queued MAP/UNMAP ops (SKIP_CPU), with the
	//    same page flags; the batch takes the next point of the VA timeline, as a GEM_VA does.
	// Queues are submitted at the end of the outermost WinScope (the mapping kernel calls and the AMM engine's group of
	// map commands open one), when full (the kernel's max ops), before anything that issues a GEM_VA itself, before a block
	// changes buffer, and by the fault handler for an access to a window with queued CPU ops (WinFaultRetry). Outside a
	// scope nothing stays queued: each call submits at once. What a window cannot express falls back to today's path:
	// GPU ops pass through to GEM_VA (counted by reason); CPU pieces make the window give its CPU side up for good
	// (WinEjectCpuLocked: placeholder over the window, every piece mapped again with mmap), counted and logged once by
	// reason. The page-table waits a VaSync would make inside a scope are made once at its end, with the same rules.
	// KYTY_DMEM_WINMAP (AddDmemWindows) adds windows over direct memory below the AMM range to the same object, with the
	// same rules; the two switches share the kernel's budget of windows per DRM file.
	static int WinMapMode() {
		static const int mode = [] {
			const char* v = std::getenv("KYTY_AMM_WINMAP");
			if (v == nullptr || v[0] == '\0') {
				return 1; // the default: on where the kernel has the ioctl
			}
			if (v[0] == '0') {
				return 0;
			}
			return v[0] == '2' ? 2 : 1;
		}();
		return mode;
	}
	// (bc250) KYTY_DMEM_WINMAP: windows over direct memory below the AMM range, read once; off by default. 1: windows at
	// start over the explicit ranges of KYTY_DMEM_WINMAP_RANGES (Saros, Ghost of Yotei: the ranges a trace showed their
	// direct maps in) and at sceKernelSetPrtAperture over each PRT aperture (Demon's Souls, GT7), the CPU side where the
	// window's range is one empty host placeholder when it opens, the GPU side always; 2: GPU side only; 0 or unset: off.
	// Windows are never closed during a run: an aperture that moves keeps its old windows (they stay valid for whatever is
	// mapped there) and the new range gets windows only while the budget lasts. The part of a range without windows maps
	// as before (per piece: mmap and GEM_VA).
	static int DmemWinMapMode() {
		static const int mode = [] {
			const char* v = std::getenv("KYTY_DMEM_WINMAP");
			if (v == nullptr || v[0] == '\0' || v[0] == '0') {
				return 0;
			}
			return v[0] == '2' ? 2 : 1;
		}();
		return mode;
	}
	static bool AnyWinMapWanted() { return WinMapMode() != 0 || DmemWinMapMode() != 0; }
	[[nodiscard]] bool WinActive() const { return Win() != nullptr; }
	[[nodiscard]] const WinMap::Stats* WinStats() const { return Win() != nullptr ? &Win()->stats : nullptr; }
	// Window count and budget (0 and 0 before any window opened).
	[[nodiscard]] uint32_t WinCount() const { return Win() != nullptr ? Win()->Count() : 0; }
	[[nodiscard]] uint32_t WinLimit() const { return Win() != nullptr ? Win()->Limit() : 0; }
	// MapView's views so far: [0] in windows with their CPU side, [1] in windows without it (GPU side only or ejected),
	// [2] outside every window (counted only once a window exists).
	[[nodiscard]] uint64_t WinViews(uint32_t k) const { return k < m_win_views.size() ? m_win_views[k].load(std::memory_order_relaxed) : 0; }

	// Windows over guest range [base, base + size) (the AMM range, at startup, before any other window). False (and
	// everything as before) when KYTY_AMM_WINMAP=0, blocks are not always-valid GTT buffers, or the kernel has no
	// windows; the reason is logged once.
	bool EnableWindows(uint64_t base, uint64_t size) {
		if (WinMapMode() == 0) {
			return false;
		}
		std::lock_guard<std::mutex> add(m_win_add_lock);
		if (m_win_amm) {
			return false;
		}
		if (!AlwaysValidWanted() || m_kfd_memory) {
			std::fprintf(stderr, "[amm-winmap] off: blocks are not always-valid GTT buffers here (KFD memory or always-valid off); "
			                     "direct memory maps as before\n");
			return false;
		}
		char  why[256] = {};
		auto* w        = WinObjectAddLocked();
		const uint32_t first = w->Count();
		if (!w->Open(base, size, WinMapMode() == 1, m_drm_fd, why, sizeof(why))) {
			std::fprintf(stderr, "[amm-winmap] off: %s; direct memory maps as before\n", why);
			return false;
		}
		m_win_amm = true;
		uint32_t cpu = 0;
		uint32_t exec = 0;
		for (uint32_t i = first; i < w->Count(); i++) {
			cpu += w->At(i).cpu.load() ? 1u : 0u;
			exec += w->At(i).exec ? 1u : 0u;
		}
		WinPublishAddLocked();
		const auto& q = w->Query();
		std::fprintf(stderr,
		             "[amm-winmap] on: %u window(s) of up to %llu GiB over 0x%llx +0x%llx (the extended/AMM guest range), CPU side on %u "
		             "(%u executable), GPU side on all; kernel: version %u, max ops %u, max pinned %llu MiB; batches %s, explicit sync %d\n",
		             w->Count() - first, static_cast<unsigned long long>(w->Chunk() >> 30u),
		             static_cast<unsigned long long>(base), static_cast<unsigned long long>(size), cpu, exec, q.version, q.max_ops,
		             static_cast<unsigned long long>(q.max_pinned >> 20u), WinScopeBatching() ? "span each mapping call" : "one per update",
		             m_va_explicit ? 1 : 0);
		return true;
	}

	// KYTY_DMEM_WINMAP: windows over the parts of direct-memory range [base, base + size) that have none yet, while the
	// budget lasts (`label` names the range in the log: "range N", "aperture N"). cpu_ok decides each window's CPU side
	// (mode 1; mode 2 opens the GPU side only). Logs one line per call that opened a window, one per window (which sides
	// it got and why not the CPU side), the first time the budget runs out, and a failed CREATE. The number of windows
	// opened. Called before the title runs (explicit ranges) or under the memory operation lock (apertures); not with
	// m_lock held.
	uint32_t AddDmemWindows(uint64_t base, uint64_t size, const char* label, const WinMap::Windows::CpuCheck& cpu_ok) {
		if (DmemWinMapMode() == 0 || size == 0) {
			return 0;
		}
		std::lock_guard<std::mutex> add(m_win_add_lock);
		if (!AlwaysValidWanted() || m_kfd_memory) {
			if (!m_dmem_win_told_off) {
				m_dmem_win_told_off = true;
				std::fprintf(stderr, "[dmem-winmap] off: blocks are not always-valid GTT buffers here (KFD memory or always-valid off); "
				                     "direct memory maps as before\n");
			}
			return 0;
		}
		auto* w        = WinObjectAddLocked();
		char  why[256] = {};
		if (!w->Init(why, sizeof(why))) {
			if (!m_dmem_win_told_off) {
				m_dmem_win_told_off = true;
				std::fprintf(stderr, "[dmem-winmap] off: %s; direct memory maps as before\n", why);
			}
			return 0;
		}
		WinMap::Windows::Added added;
		w->AddRange(base, size, DmemWinMapMode() == 1 ? cpu_ok : WinMap::Windows::CpuCheck(), m_drm_fd, &added);
		WinPublishAddLocked();
		uint32_t cpu = 0;
		for (uint32_t k = 0; k < added.count; k++) {
			cpu += added.windows[k].cpu ? 1u : 0u;
		}
		m_dmem_win_opened += added.count;
		if (added.count != 0 || added.error != 0) {
			std::fprintf(stderr,
			             "[dmem-winmap] %s 0x%llx +0x%llx: %u window(s) opened, CPU and GPU side %u, GPU side only %u; %llu MiB already in "
			             "windows, %llu MiB left without (maps as before); windows of the DRM file %u of %u (mode %d)\n",
			             label, static_cast<unsigned long long>(base), static_cast<unsigned long long>(size), added.count, cpu, added.count - cpu,
			             static_cast<unsigned long long>(added.already >> 20u), static_cast<unsigned long long>(added.left_size >> 20u), w->Count(),
			             w->Limit(), DmemWinMapMode());
			for (uint32_t k = 0; k < added.count; k++) {
				const auto& o = added.windows[k];
				if (o.cpu) {
					std::fprintf(stderr, "[dmem-winmap]   window %u 0x%llx +0x%llx: CPU and GPU side%s\n", o.id, static_cast<unsigned long long>(o.va),
					             static_cast<unsigned long long>(o.size), o.exec ? "" : " (not executable)");
				} else {
					std::fprintf(stderr, "[dmem-winmap]   window %u 0x%llx +0x%llx: GPU side only (%s)\n", o.id, static_cast<unsigned long long>(o.va),
					             static_cast<unsigned long long>(o.size), o.why);
				}
			}
		}
		if (added.error != 0) {
			std::fprintf(stderr, "[dmem-winmap] %s: CREATE at 0x%llx failed: %s; the rest (%llu MiB) maps as before\n", label,
			             static_cast<unsigned long long>(added.left_va), std::strerror(-added.error),
			             static_cast<unsigned long long>(added.left_size >> 20u));
		}
		if (added.budget) {
			m_dmem_win_budget_out++;
			if (m_dmem_win_budget_out == 1) {
				std::fprintf(stderr,
				             "[dmem-winmap] %s: window budget used up (%u of %u windows of the DRM file): 0x%llx, %llu MiB of it maps as before "
				             "(per piece); logged once, later ranges without budget only counted\n",
				             label, w->Count(), w->Limit(), static_cast<unsigned long long>(added.left_va),
				             static_cast<unsigned long long>(added.left_size >> 20u));
			}
		}
		return added.count;
	}
	// Ranges that found the budget used up so far (0 when it never ran out).
	[[nodiscard]] uint32_t DmemWinBudgetOut() const {
		std::lock_guard<std::mutex> add(m_win_add_lock);
		return m_dmem_win_budget_out;
	}

	// The per-thread scope state: depth, and the page-table wait the thread's VaSyncs left for the scope's end.
	struct WinThreadState {
		uint32_t depth     = 0;
		bool     need      = false; // a VaSync with waiting on saw queued GPU ops
		bool     defer_all = true;  // ... and all of them allowed DeferVaPoint
		bool     after_map = false; // BindView's KFD flush-on-map for a view in a PRT aperture
	};
	static WinThreadState& WinThread() {
		thread_local WinThreadState s {};
		return s;
	}
	// Ops wait in the queue until the scope ends; not with the experiments that read the VA point at each update
	// (KYTY_NATIVE_GPU_VM_COMPLETION, _VM_UNLOCKED_WAIT, _PRT_STRICT_FENCE) or KYTY_AMM_WINMAP_BATCH=0: one batch per call.
	static bool WinScopeBatching() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_AMM_WINMAP_BATCH");
			return !(v != nullptr && v[0] == '0') && !VmCompletionWanted() && !VmUnlockedWaitWanted() && !StrictPrtFenceWanted();
		}();
		return on;
	}
	static bool WinBatchHere() { return WinThread().depth != 0 && WinScopeBatching(); }

	// Around a mapping call: the window ops it queues are submitted when the outermost scope of the thread ends. A no-op
	// without windows. Must not be opened or closed with m_lock held.
	class WinScope {
	public:
		explicit WinScope(const GemBacking* g): m_gem(g != nullptr && g->Win() != nullptr ? g : nullptr) {
			if (m_gem != nullptr) {
				WinThread().depth++;
			}
		}
		~WinScope() {
			if (m_gem != nullptr && --WinThread().depth == 0) {
				m_gem->WinScopeEnd();
			}
		}
		WinScope(const WinScope&)            = delete;
		WinScope& operator=(const WinScope&) = delete;

	private:
		const GemBacking* m_gem;
	};

	// UnmapRun's CPU side: 0 when [vaddr, vaddr + size) touches no window with its CPU side (the caller maps its
	// placeholder as before), 1 done (window parts queued, other parts given their placeholder), -1 a placeholder failed.
	int WinCpuUnmap(uint64_t vaddr, uint64_t size) const {
		if (Win() == nullptr || !Win()->CpuTouches(vaddr, size)) {
			return 0;
		}
		bool       ok = true;
		WinCpuLock cpu(*this);
		Win()->Split(vaddr, size, [&](int i, uint64_t va, uint64_t len, uint64_t) {
			if (i >= 0 && Win()->At(static_cast<uint32_t>(i)).cpu.load(std::memory_order_acquire)) {
				Win()->At(static_cast<uint32_t>(i)).pieces.Erase(va, len);
				WinCpuEnqueueLocked(static_cast<uint32_t>(i), {va, len, 0, 0, WinMap::Uapi::kUnmap, WinMap::Uapi::kSkipGpu, 0});
				return;
			}
			void* const at = reinterpret_cast<void*>(va);
			ok = ::mmap(at, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == at && ok;
		});
		if (!WinBatchHere()) {
			WinFlushCpuLocked();
		}
		return ok ? 1 : -1;
	}

	// A protection change (mprotect, the page tracker) of mapped bytes: 0 when the range touches no window with its CPU
	// side (the caller calls mprotect as before), 1 done, -1 an mprotect outside the windows failed. Execute-only and
	// write-only pages map readable too (WinMap::CpuProt).
	int WinCpuProtect(uint64_t vaddr, uint64_t size, int prot) const {
		if (Win() == nullptr || !Win()->CpuTouches(vaddr, size)) {
			return 0;
		}
		bool                              ok = true;
		const uint32_t                    cp = WinMap::CpuProt(prot);
		std::vector<WinMap::Uapi::Op>     ops;
		WinCpuLock                        cpu(*this);
		Win()->Split(vaddr, size, [&](int i, uint64_t va, uint64_t len, uint64_t) {
			if (i >= 0 && Win()->At(static_cast<uint32_t>(i)).cpu.load(std::memory_order_acquire)) {
				auto& w = Win()->At(static_cast<uint32_t>(i));
				if ((cp & WinMap::Uapi::kCpuExec) == 0 || w.exec) {
					ops.clear();
					w.pieces.Protect(va, len, cp, [&](uint64_t start, const WinMap::Piece& p) {
						ops.push_back(cp != 0 ? WinMap::Uapi::Op {start, p.end - start, p.inner, p.handle, WinMap::Uapi::kMap, cp | WinMap::Uapi::kSkipGpu, 0}
						                      : WinMap::Uapi::Op {start, p.end - start, 0, 0, WinMap::Uapi::kUnmap, WinMap::Uapi::kSkipGpu, 0});
					});
					for (const auto& op: ops) {
						WinCpuEnqueueLocked(static_cast<uint32_t>(i), op);
					}
					return;
				}
				WinEjectCpuLocked(static_cast<uint32_t>(i), WinMap::kEjectExec);
			}
			ok = ::mprotect(reinterpret_cast<void*>(va), len, prot) == 0 && ok;
		});
		if (!WinBatchHere()) {
			WinFlushCpuLocked();
		}
		return ok ? 1 : -1;
	}

	// A private (anonymous) commit is about to go into [vaddr, vaddr + size): each window there gives its CPU side up.
	void WinEjectRange(uint64_t vaddr, uint64_t size, uint32_t reason) const {
		if (Win() == nullptr || !Win()->CpuTouches(vaddr, size)) {
			return;
		}
		WinCpuLock cpu(*this);
		Win()->Split(vaddr, size, [&](int i, uint64_t, uint64_t, uint64_t) {
			if (i >= 0) {
				WinEjectCpuLocked(static_cast<uint32_t>(i), reason);
			}
		});
	}

	// The fault handler (Memory::HandleGpuFault), for any access fault at `addr`: true when the access is to be retried
	// because a window's CPU side changed under it (queued CPU ops now submitted, or the window was giving its CPU side
	// up). An access where nothing is mapped in a window gets SEGV_MAPERR where the placeholder gave SEGV_ACCERR; Kyty's
	// handlers do not look at si_code. One retry per address in a row, so a real fault still reaches the other handlers.
	bool WinFaultRetry(uint64_t addr) const noexcept {
		const WinMap::Windows* win = Win();
		if (win == nullptr) {
			return false;
		}
		const int i = win->Find(addr);
		if (i < 0) {
			return false;
		}
		static thread_local uint64_t retried = 0;
		if (m_win_ejecting.load(std::memory_order_acquire) != 0) {
			while (m_win_ejecting.load(std::memory_order_acquire) != 0) {
				::sched_yield();
			}
			retried = addr;
			return true;
		}
		const auto& w = win->At(static_cast<uint32_t>(i));
		if (w.cpu_queued.load(std::memory_order_acquire) != 0 && m_win_cpu_owner.load(std::memory_order_relaxed) != WinTid()) {
			{
				WinCpuLock cpu(*this);
				WinFlushCpuWindowLocked(static_cast<uint32_t>(i));
			}
			retried = addr;
			return true;
		}
		if (w.ejected.load(std::memory_order_acquire) != 0 && retried != addr) {
			retried = addr;
			return true;
		}
		retried = 0;
		return false;
	}

private:
	// The published window object (null until it holds a window); acquire, so a reader sees the entries it publishes.
	[[nodiscard]] WinMap::Windows* Win() const { return m_win.load(std::memory_order_acquire); }
	// The window object, created at the first range added; not published until it holds a window. m_win_add_lock held.
	WinMap::Windows* WinObjectAddLocked() {
		if (m_win_own == nullptr) {
			const int fd = m_drm_fd;
			m_win_own    = new WinMap::Windows([fd](unsigned long request, void* arg) { return ::ioctl(fd, request, arg) == -1 ? -errno : 0; });
		}
		return m_win_own;
	}
	// Publishes the object once it holds a window (under m_lock, as the AMM windows always were); later windows publish
	// themselves through the object's count. m_win_add_lock held.
	void WinPublishAddLocked() {
		if (m_win_own != nullptr && m_win_own->Count() != 0 && Win() == nullptr) {
			GemLockSite                 gem_lock_site(__func__);
			std::lock_guard<TimedMutex> lock(m_lock);
			m_win.store(m_win_own, std::memory_order_release);
		}
	}
	static int WinTid() {
		static thread_local int tid = 0;
		if (tid == 0) {
			tid = static_cast<int>(::syscall(SYS_gettid));
		}
		return tid;
	}
	class WinCpuLock {
	public:
		explicit WinCpuLock(const GemBacking& g): m_g(g) {
			m_g.m_win_cpu_lock.lock();
			m_g.m_win_cpu_owner.store(WinTid(), std::memory_order_relaxed);
		}
		~WinCpuLock() {
			m_g.m_win_cpu_owner.store(0, std::memory_order_relaxed);
			m_g.m_win_cpu_lock.unlock();
		}
		WinCpuLock(const WinCpuLock&)            = delete;
		WinCpuLock& operator=(const WinCpuLock&) = delete;

	private:
		const GemBacking& m_g;
	};

	void WinNote(uint32_t reason, const char* detail) const {
		Win()->stats.reasons[reason].fetch_add(1, std::memory_order_relaxed);
		static std::array<std::atomic<bool>, WinMap::kReasonCount> told {};
		if (!told[reason].exchange(true)) {
			std::fprintf(stderr, "[amm-winmap] first fallback, %s: %s\n", WinMap::ReasonName(reason), detail);
		}
	}

	[[nodiscard]] bool IsAlwaysValidHandle(uint32_t handle) const {
		std::lock_guard<std::mutex> lock(m_av_lock);
		return m_av_handles.count(handle) != 0;
	}
	void NoteAlwaysValidHandle(uint32_t handle, bool add) const {
		if (!AnyWinMapWanted()) {
			return;
		}
		std::lock_guard<std::mutex> lock(m_av_lock);
		if (add) {
			m_av_handles.insert(handle);
		} else {
			m_av_handles.erase(handle);
		}
	}

	// m_win_cpu_lock held.
	void WinCpuEnqueueLocked(uint32_t i, const WinMap::Uapi::Op& op) const {
		auto& w = Win()->At(i);
		w.cpu_ops.push_back(op);
		w.cpu_queued.store(static_cast<uint32_t>(w.cpu_ops.size()), std::memory_order_release);
		if (w.cpu_ops.size() >= Win()->MaxOps()) {
			WinFlushCpuWindowLocked(i);
		}
	}
	void WinFlushCpuWindowLocked(uint32_t i) const {
		auto& w = Win()->At(i);
		if (w.cpu_ops.empty()) {
			return;
		}
		uint64_t       point = 0;
		uint32_t       done  = 0;
		uint32_t       fail  = ~0u;
		const uint32_t n     = static_cast<uint32_t>(w.cpu_ops.size());
		const int      r     = Win()->Submit(i, w.cpu_ops.data(), n, 0, 0, nullptr, &point, &done, &fail, false);
		w.cpu_ops.clear();
		w.cpu_queued.store(0, std::memory_order_release);
		if (r != 0) {
			char detail[160];
			std::snprintf(detail, sizeof(detail), "CPU batch of %u ops in window %u refused at op %u (%u applied): %s", n, w.id, fail, done,
			              std::strerror(-r));
			std::fprintf(stderr, "[amm-winmap] %s\n", detail);
			WinEjectCpuLockedNoted(i, WinMap::kEjectBatch, detail);
		}
	}
	void WinFlushCpuLocked() const {
		for (uint32_t i = 0; i < Win()->Count(); i++) {
			WinFlushCpuWindowLocked(i);
		}
	}

	// Window `i` gives its CPU side up for good: a PROT_NONE placeholder over the whole window (a whole munmap, which the
	// kernel allows; the GPU mappings stay), then every piece of the table mapped again as MapView maps it without
	// windows. Accesses meanwhile wait in WinFaultRetry. m_win_cpu_lock held; the buffers of the pieces are the ones the
	// table names (a block changes buffer only after WinSettleBackingUnlocked).
	void WinEjectCpuLocked(uint32_t i, uint32_t reason) const {
		char detail[96];
		std::snprintf(detail, sizeof(detail), "window %u", Win()->At(i).id);
		WinEjectCpuLockedNoted(i, reason, detail);
	}
	void WinEjectCpuLockedNoted(uint32_t i, uint32_t reason, const char* detail) const {
		auto& w = Win()->At(i);
		if (!w.cpu.load(std::memory_order_acquire)) {
			return;
		}
		struct timespec t0 {};
		clock_gettime(CLOCK_MONOTONIC, &t0);
		m_win_ejecting.fetch_add(1, std::memory_order_seq_cst);
		w.cpu_ops.clear();
		w.cpu_queued.store(0, std::memory_order_release);
		void* const at = reinterpret_cast<void*>(w.va);
		if (::mmap(at, w.size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != at) {
			std::fprintf(stderr, "[amm-winmap] window %u: the placeholder over it failed: %s\n", w.id, std::strerror(errno));
			std::abort();
		}
		w.cpu.store(false, std::memory_order_release);
		uint64_t pieces = 0;
		uint64_t failed = 0;
		w.pieces.ForEachAll([&](uint64_t start, const WinMap::Piece& p) {
			if (p.prot == 0) {
				return;
			}
			Bo bo;
			bo.handle       = p.handle;
			bo.mmap_offset  = p.mmap_offset;
			bo.always_valid = true;
			pieces++;
			if (!MapBoPiece(bo, p.bo_size, p.inner, p.end - start, WinMap::HostProt(p.prot), reinterpret_cast<void*>(start))) {
				failed++;
			}
		});
		w.pieces.Clear();
		w.ejected.fetch_add(1, std::memory_order_release);
		m_win_ejecting.fetch_sub(1, std::memory_order_seq_cst);
		struct timespec t1 {};
		clock_gettime(CLOCK_MONOTONIC, &t1);
		const double ms = static_cast<double>((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec)) / 1e6;
		WinNote(reason, detail);
		std::fprintf(stderr, "[amm-winmap] window %u (0x%llx +0x%llx): CPU side given up (%s): %llu piece(s) mapped again with mmap, %llu failed, "
		             "in %.1f ms (faulting threads waited); its GPU side stays batched\n",
		             w.id, static_cast<unsigned long long>(w.va), static_cast<unsigned long long>(w.size), WinMap::ReasonName(reason),
		             static_cast<unsigned long long>(pieces), static_cast<unsigned long long>(failed), ms);
	}

	// m_lock held: a buffer under backing [offset, offset + size) is about to change (promotion of a resident block,
	// export, demotion, carve): queued GPU ops go out while their handles are open, and each window with a CPU piece of
	// those bytes gives its CPU side up (the window cannot map the new buffer when it is not always valid, and its pieces
	// name the old one).
	void WinSettleBackingUnlocked(uint64_t offset, uint64_t size) const {
		if (Win() == nullptr) {
			return;
		}
		WinFlushGpuUnlocked();
		WinCpuLock cpu(*this);
		for (uint32_t i = 0; i < Win()->Count(); i++) {
			auto& w = Win()->At(i);
			if (w.cpu.load(std::memory_order_acquire) && w.pieces.RefersTo(offset, size)) {
				WinEjectCpuLocked(i, WinMap::kEjectBacking);
			}
		}
	}

	// MapView's piece [dst, dst + part) of backing `backing` (m_lock held): window parts are queued, after giving the
	// window's CPU side up if the bytes cannot go through it; the other parts are mapped as before.
	template <typename BoT> // Bo is declared further down
	bool WinCpuMapPieceUnlocked(const BoT& bo, uint64_t bo_size, uint64_t inner, bool resident, bool carved, uint64_t dst, uint64_t part,
	                            uint64_t backing, int prot) const {
		bool       ok = true;
		WinCpuLock cpu(*this);
		Win()->Split(dst, part, [&](int i, uint64_t va, uint64_t len, uint64_t delta) {
			if (i >= 0 && Win()->At(static_cast<uint32_t>(i)).cpu.load(std::memory_order_acquire)) {
				auto&          w   = Win()->At(static_cast<uint32_t>(i));
				const uint32_t cp  = WinMap::CpuProt(prot);
				uint32_t       why = WinMap::kReasonCount;
				if (carved) {
					why = WinMap::kEjectCarve;
				} else if (!resident || !bo.always_valid || bo.dmabuf_fd >= 0) {
					why = WinMap::kEjectNonResident;
				} else if ((cp & WinMap::Uapi::kCpuExec) != 0 && !w.exec) {
					why = WinMap::kEjectExec;
				}
				if (why == WinMap::kReasonCount) {
					WinMap::Piece p;
					p.backing     = backing + delta;
					p.inner       = inner + delta;
					p.bo_size     = bo_size;
					p.mmap_offset = bo.mmap_offset;
					p.handle      = bo.handle;
					p.prot        = cp;
					w.pieces.Set(va, len, p);
					WinCpuEnqueueLocked(static_cast<uint32_t>(i),
					                    cp != 0 ? WinMap::Uapi::Op {va, len, inner + delta, bo.handle, WinMap::Uapi::kMap, cp | WinMap::Uapi::kSkipGpu, 0}
					                            : WinMap::Uapi::Op {va, len, 0, 0, WinMap::Uapi::kUnmap, WinMap::Uapi::kSkipGpu, 0});
					return;
				}
				WinEjectCpuLocked(static_cast<uint32_t>(i), why);
			}
			void* const at     = reinterpret_cast<void*>(va);
			const bool  mapped = resident ? MapBoPiece(bo, bo_size, inner + delta, len, prot, at)
			                              : ::mmap(at, len, prot, MAP_SHARED | MAP_FIXED, m_mem_fd, static_cast<off_t>(backing + delta)) == at;
			ok = mapped && ok;
		});
		return ok;
	}

	[[nodiscard]] bool WinGpuQueuedUnlocked() const { return m_win_gpu_queued.load(std::memory_order_acquire) != 0; }

	// VaOp of an update inside the windows (m_lock held): queued as a window op and 0, or kWinPass for GEM_VA (after the
	// queue went out, so the updates keep their order).
	static constexpr int kWinPass = 1;
	int WinVaOpUnlocked(uint32_t op, uint32_t handle, uint64_t vaddr, uint64_t offset_in_bo, uint64_t size, uint32_t page_flags) const {
		if (!Win()->Overlaps(vaddr, size)) {
			return kWinPass;
		}
		uint32_t reason = WinMap::kReasonCount;
		uint32_t kind   = 0;
		uint32_t gflags = 0;
		if (!Win()->Covers(vaddr, size)) {
			reason = WinMap::kPassEdge;
		} else if (op == AMDGPU_VA_OP_REPLACE && handle != 0) {
			if ((page_flags & ~WinMap::Uapi::kGpuMapFlags) != 0) {
				reason = WinMap::kPassFlags;
			} else if (!IsAlwaysValidHandle(handle)) {
				reason = WinMap::kPassHandle;
			} else {
				kind   = WinMap::Uapi::kMap;
				gflags = page_flags;
			}
		} else if (op == AMDGPU_VA_OP_REPLACE && handle == 0 && page_flags == AMDGPU_VM_PAGE_PRT) {
			kind   = WinMap::Uapi::kUnmap;
			gflags = WinMap::Uapi::kGpuPrt;
		} else if (op == AMDGPU_VA_OP_CLEAR) {
			kind = WinMap::Uapi::kUnmap;
		} else {
			reason = WinMap::kPassKind;
		}
		if (reason != WinMap::kReasonCount) {
			char detail[128];
			std::snprintf(detail, sizeof(detail), "GEM_VA op %u handle %u flags 0x%x at 0x%llx +0x%llx", op, handle, page_flags,
			              static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size));
			WinNote(reason, detail);
			WinFlushGpuUnlocked();
			return kWinPass;
		}
		if (m_va_trace != nullptr) {
			m_va_trace->push_back({op, handle, vaddr, size, page_flags});
		}
		if (VaJournal::On()) {
			VaJournal::Op(op, 0, handle, page_flags, vaddr, size, offset_in_bo, 0, VaChanges(), 0);
		}
		Win()->Split(vaddr, size, [&](int i, uint64_t va, uint64_t len, uint64_t delta) {
			auto& w = Win()->At(static_cast<uint32_t>(i));
			w.gpu_ops.push_back({va, len, kind == WinMap::Uapi::kMap ? offset_in_bo + delta : 0, kind == WinMap::Uapi::kMap ? handle : 0, kind,
			                     WinMap::Uapi::kSkipCpu, gflags});
			m_win_gpu_queued.fetch_add(1, std::memory_order_release);
			if (w.gpu_ops.size() >= Win()->MaxOps()) {
				WinFlushGpuWindowUnlocked(static_cast<uint32_t>(i));
			}
		});
		TrackPrtPiecesUnlocked(op, handle, vaddr, size, page_flags);
		return WinBatchHere() ? 0 : WinFlushGpuUnlocked();
	}

	int WinFlushGpuUnlocked() const {
		if (Win() == nullptr) {
			return 0;
		}
		int result = 0;
		for (uint32_t i = 0; i < Win()->Count(); i++) {
			const int r = WinFlushGpuWindowUnlocked(i);
			result      = r != 0 ? r : result;
		}
		return result;
	}
	// One batch: one timeline point, as one GEM_VA. A refused batch turns window GPU ops off for good: the ops not
	// applied go out as GEM_VA now (logged by VaOpDirect if they fail too) and later updates pass through.
	int WinFlushGpuWindowUnlocked(uint32_t i) const {
		auto& w = Win()->At(i);
		if (w.gpu_ops.empty()) {
			return 0;
		}
		uint64_t       point = 0;
		uint32_t       done  = 0;
		uint32_t       fail  = ~0u;
		const uint32_t n     = static_cast<uint32_t>(w.gpu_ops.size());
		const int      r     = Win()->Submit(i, w.gpu_ops.data(), n, m_va_flag10 ? kVmExplicitSync : 0u, m_va_syncobj,
		                                     m_va_syncobj != 0 ? &m_va_next_point : nullptr, &point, &done, &fail, true);
		m_win_gpu_queued.fetch_sub(n, std::memory_order_release);
		if (done != 0) {
			m_va_issued.fetch_add(done, std::memory_order_release);
			// A MarkVaStale while these ops waited (UnbindView, an over-PRT bind) came before their update: mark again now.
			if (m_win_stale_pending.exchange(false, std::memory_order_acq_rel)) {
				m_va_changes.fetch_add(1, std::memory_order_release);
			}
		}
		if (point != 0) {
			uint64_t bytes = 0;
			for (uint32_t k = 0; k < done; k++) {
				bytes += w.gpu_ops[k].size;
			}
			m_va_point                                     = point;
			m_va_point_pub.store(point, std::memory_order_release);
			m_va_recent[m_va_point % m_va_recent.size()] = {m_va_point, AMDGPU_VA_OP_REPLACE, 1u, bytes};
		}
		if (r != 0) {
			char detail[160];
			std::snprintf(detail, sizeof(detail), "GPU batch of %u ops in window %u refused at op %u (%u applied): %s; GPU updates go back to GEM_VA", n,
			              w.id, fail, done, std::strerror(-r));
			std::fprintf(stderr, "[amm-winmap] %s\n", detail);
			WinNote(WinMap::kGpuOff, detail);
			m_win_gpu_off = true;
			std::vector<WinMap::Uapi::Op> rest(w.gpu_ops.begin() + done, w.gpu_ops.end());
			w.gpu_ops.clear();
			for (const auto& o: rest) {
				if (o.op == WinMap::Uapi::kMap) {
					VaOpDirect(AMDGPU_VA_OP_REPLACE, o.handle, o.va, o.offset, o.size, o.gpu_flags);
				} else if (o.gpu_flags == WinMap::Uapi::kGpuPrt) {
					VaOpDirect(AMDGPU_VA_OP_REPLACE, 0, o.va, 0, o.size, AMDGPU_VM_PAGE_PRT);
				} else {
					VaOpDirect(AMDGPU_VA_OP_CLEAR, 0, o.va, 0, o.size);
				}
			}
			return r;
		}
		w.gpu_ops.clear();
		return 0;
	}

	// The end of a thread's outermost WinScope: both queues go out, then the page-table wait its VaSyncs left, made as
	// VaSync::Finish makes it (deferred, the KFD flush on map, the DeferVaSync scope's point, or a wait now).
	void WinScopeEnd() const {
		auto&                       t = WinThread();
		GemLockSite                 gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		WinFlushGpuUnlocked();
		{
			WinCpuLock cpu(*this);
			WinFlushCpuLocked();
		}
		if (t.need) {
			const uint64_t point = m_va_point;
			const bool     later = t.defer_all && VaDeferWanted();
			if (later) {
				DeferVaPoint(point);
			}
			const bool flushed = KfdFlushOnMap() && AfterMap(point, later ? 8u : 50u);
			if (!later && !flushed) {
				auto& d = DeferredVa();
				if (d.depth != 0 && d.gem == this) {
					d.point = std::max(d.point, point);
				} else {
					WaitVaUpdates();
				}
			}
		} else if (t.after_map && KfdFlushOnMap()) {
			AfterMap(m_va_point);
		}
		t.need      = false;
		t.defer_all = true;
		t.after_map = false;
		WinReportUnlocked();
	}

	// KYTY_AMM_STATS=1: one "[amm-winmap]" line per 10 s with a scope ending, the counts of the interval and the totals.
	void WinReportUnlocked() const {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_AMM_STATS");
			return v != nullptr && v[0] == '1';
		}();
		if (!on) {
			return;
		}
		struct timespec now {};
		clock_gettime(CLOCK_MONOTONIC_COARSE, &now);
		if (now.tv_sec < m_win_report_at) {
			return;
		}
		const bool first  = m_win_report_at == 0;
		m_win_report_at   = now.tv_sec + 10;
		const auto& s     = Win()->stats;
		const std::array<uint64_t, 5> cur {s.cpu_batches.load(), s.gpu_batches.load(), s.cpu_ops.load(), s.gpu_ops.load(), s.ioctl_ns.load()};
		std::array<uint64_t, 5>       d {};
		for (size_t k = 0; k < cur.size(); k++) {
			d[k] = cur[k] - m_win_last[k];
		}
		m_win_last = cur;
		if (first) {
			return;
		}
		uint32_t cpu_on = 0;
		for (uint32_t i = 0; i < Win()->Count(); i++) {
			cpu_on += Win()->At(i).cpu.load() ? 1u : 0u;
		}
		const uint64_t batches = d[0] + d[1];
		const auto     r       = [&](uint32_t k) { return static_cast<unsigned long long>(s.reasons[k].load()); };
		std::fprintf(stderr,
		             "[amm-winmap] 10s: batches cpu %llu gpu %llu, ops cpu %llu gpu %llu, %.1f ops/batch, ioctl %.2f ms (%.1f us/batch), retries %llu | "
		             "total: cpu pages mapped %llu unmapped %llu; gpu pass-through flags %llu handle %llu kind %llu edge %llu; "
		             "ejects non-resident %llu carve %llu exec %llu commit %llu backing %llu cpu-batch %llu; gpu-batch-off %llu; windows with CPU side %u/%u; "
		             "views in CPU-side windows %llu, in windows without CPU side %llu, outside %llu\n",
		             static_cast<unsigned long long>(d[0]), static_cast<unsigned long long>(d[1]), static_cast<unsigned long long>(d[2]),
		             static_cast<unsigned long long>(d[3]), batches != 0 ? static_cast<double>(d[2] + d[3]) / static_cast<double>(batches) : 0.0,
		             static_cast<double>(d[4]) / 1e6, batches != 0 ? static_cast<double>(d[4]) / 1e3 / static_cast<double>(batches) : 0.0,
		             static_cast<unsigned long long>(s.retries.load()), static_cast<unsigned long long>(s.cpu_pages_mapped.load()),
		             static_cast<unsigned long long>(s.cpu_pages_unmapped.load()), r(WinMap::kPassFlags), r(WinMap::kPassHandle),
		             r(WinMap::kPassKind), r(WinMap::kPassEdge), r(WinMap::kEjectNonResident), r(WinMap::kEjectCarve), r(WinMap::kEjectExec),
		             r(WinMap::kEjectCommit), r(WinMap::kEjectBacking), r(WinMap::kEjectBatch), r(WinMap::kGpuOff), cpu_on, Win()->Count(),
		             static_cast<unsigned long long>(WinViews(0)), static_cast<unsigned long long>(WinViews(1)), static_cast<unsigned long long>(WinViews(2)));
	}

public:
    // Experimental: a mapping completion fence is part of the sparse-memory
    // publication contract too. Do not silently publish an incomplete map.
    static bool StrictPrtFenceWanted() {
        static const bool on=[] { const char* p=std::getenv("KYTY_NATIVE_GPU_PRT_STRICT_FENCE"); return p && p[0]=='1'; }();
        return on;
    }
    bool StrictPrtFence(uint64_t vaddr,uint64_t size) const {
        return StrictPrtFenceWanted() && m_va_explicit && m_va_syncobj != 0 &&
            (InPrtApertureUnlocked(vaddr,size) || InPrtNetUnlocked(vaddr,size));
    }
    bool CompletePrtFence(const char* operation,uint64_t vaddr,uint64_t size) const {
        const bool ok=WaitVaUpdates(50);
        static std::atomic<uint64_t> count{0};
        const auto n=count.fetch_add(1,std::memory_order_relaxed)+1;
        if(!ok || n==1 || n%10000==0)
            std::fprintf(stderr,"[prt-fence] %s va=0x%llx size=0x%llx point=%llu ok=%d count=%llu\n",operation,
                (unsigned long long)vaddr,(unsigned long long)size,(unsigned long long)m_va_point,ok,(unsigned long long)n);
        return ok;
    }
    bool BindView(uint64_t vaddr, uint64_t size, uint64_t offset) {
		VaJournal::Scope va_journal_scope(VaJournal::tBind);
		if (size == 0 || !EnsureRange(offset, size)) {
			return false;
		}
		GemLockSite gem_lock_site(__func__);
		std::unique_lock<TimedMutex> lock(m_lock);
		EraseMappingIndexUnlocked(GpuMappingIndex::Kind::Direct, vaddr, vaddr + size);
		const uint64_t changes0 = VaChanges(); // KYTY_GEM_PENDING_INDEX (PendingFinishUnlocked)
        const bool strict=StrictPrtFence(vaddr,size);
        VaSync va_sync(*this, !InPrtApertureUnlocked(vaddr,size));
        const auto presplit_start=m_va_point;
        bool over_prt = false;
        if (!PreSplitNetUnlocked(vaddr, size, over_prt)) {
            return false;
        }
        if(strict && m_va_point!=presplit_start && !CompletePrtFence("presplit",vaddr,size)) {
            va_sync.on=false;
            return false;
        }
		bool                        any_carve = false;
		// GEM_VA2: the view's pieces go out together (the pre-split's PRT ops above stayed their own ioctls).
		Va2Batch batch(*this);
		bool ok = ForEachBackingPiece(offset, size,
		                                    [&](const Bo& bo, uint64_t, uint64_t inner, bool resident, bool carved, uint64_t done, uint64_t part) {
			if (carved) {
				any_carve = true; // a display buffer's carve is not always valid: the CS ordering is per buffer, so it waits
				return ReplaceBufferPieceUnlocked(bo.handle, vaddr + done, inner, part, kRwxPageFlags, true) == 0;
			}
			return VaReplace(resident ? bo.handle : m_dummy.handle, vaddr + done, inner, offset + done, part, true) == 0;
		});
		ok = batch.Flush() == 0 && ok;
		if (over_prt) {
			MarkVaStale(); // a KFD queue may hold the PRT translations (zeros) of the hole
		}
		va_sync.defer = !any_carve;
		if (strict && m_va_point != va_sync.start) {
			va_sync.on = false;
			if (ok) {
				ok = CompletePrtFence("bind", vaddr, size);
			}
		}
		// KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP: a view inside a PRT aperture too (va_sync is off for those): queued KFD work may
		// write the committed pages at once (SAROS: atomics, which fault on a sparse page where a plain write is dropped).
		if (KfdFlushOnMap() && !va_sync.on && m_va_point != va_sync.start) {
			AfterMap(m_va_point);
		} else if (KfdFlushOnMap() && !va_sync.on && WinBatchHere() && WinGpuQueuedUnlocked()) {
			WinThread().after_map = true; // made at the scope's end, after the batch
		}
		auto it = m_views.find(vaddr);
		if (it != m_views.end() && it->second.size == size && it->second.offset == offset) {
			it->second.gpu = ok;
		} else {
			EraseViewsUnlocked(vaddr, size);
			SetViewUnlocked(vaddr, View {size, offset, ok});
		}
		// Publish only after the existing page-table wait. Unrelated lookups can proceed while
		// it waits; a pending/replaced range is not advertised as ready for GPU writes.
        if (VmUnlockedWaitWanted() && m_va_syncobj && va_sync.on && m_va_point!=va_sync.start) {
            const uint64_t point=m_va_point;
            va_sync.on=false; // destructor does not read shared state after unlock
            if(ok) ReplaceMappingIndexUnlocked(GpuMappingIndex::Kind::Direct,{vaddr,vaddr+size,true,point,offset});
            lock.unlock();
            WaitVaPointUnlocked(point,vaddr,size);
            return ok;
        }
		// KYTY_GEM_PENDING_INDEX: published once the update landed, the wait without m_lock (or at the scope's end).
		if (PendingIndexOn()) {
			std::vector<GpuMappingIndex::Range> ranges;
			if (ok) {
				ranges.push_back({vaddr, vaddr + size, true, 0, offset});
			}
			if (PendingFinishUnlocked(va_sync, lock, GpuMappingIndex::Kind::Direct, ranges, changes0)) {
				return ok;
			}
		}
        va_sync.Finish();
        if (ok) {
            ReplaceMappingIndexUnlocked(GpuMappingIndex::Kind::Direct, {vaddr, vaddr + size, true, VmCompletionWanted() && m_va_syncobj ? m_va_point : 0, offset});
		}
		return ok;
	}

	// The guest memory type of backing bytes [offset, offset + size), as direct memory is allocated.
	// The PS5 kernel maps the title's shared memory (type 12, SCE_KERNEL_MTYPE_C_SHARED: ASTRO BOT and My
	// First Gran Turismo keep there the labels the CPU reads and writes) with MTYPE C_RW_S, and its
	// GPU-only memory (11, SCE_KERNEL_MTYPE_C) with C_RW_US, amdgpu's NC. Views of a coherent type map
	// with CoherentMtype(), the others with the default (NC). On by default for type 12 where amdgpu has
	// C_RW_S (the patched one), as on the PS5: the GPU then reads the title's CPU stores without stale
	// GL2 lines, and KFD queues need no GL2 write-back and invalidate before each IB (KfdQueue::Submit).
	// Gran Turismo 7 race: frames over 20 ms 1.7% instead of 3.9%, 58 fps instead of 54. The stock
	// amdgpu would map it CC, which cost GT7 its GPU time (median 15.2 ms instead of 13.3, 90th
	// percentile 25 ms, 50 fps): there it stays NC with the invalidates unless asked for.
	// KYTY_NATIVE_GPU_COHERENT_TYPES: comma-separated types (12 as the PS5); "none" maps everything NC.
	// A map with a type and mtypeprotect re-type the bytes they cover (the PS5 keeps the type with the direct memory
	// area, not with the allocation). True when that changes how they map (coherent or not).
	bool SetMemoryType(uint64_t offset, uint64_t size, int type) {
		if (size == 0) {
			return false;
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		const uint64_t end      = offset + size;
		const bool     coherent = CoherentType(type);
		if (GarlicWanted()) {
			SetRange(m_garlic, offset, end, std::find(GarlicTypes().begin(), GarlicTypes().end(), type) != GarlicTypes().end());
		}
		auto           it       = m_coherent.lower_bound(offset);
		if (it != m_coherent.begin() && std::prev(it)->second > offset) {
			it = std::prev(it);
		}
		uint64_t covered = 0;
		for (auto c = it; c != m_coherent.end() && c->first < end; ++c) {
			covered += std::min(end, c->second) - std::max(offset, c->first);
		}
		if (covered == (coherent ? size : 0)) {
			return false;
		}
		while (it != m_coherent.end() && it->first < end) {
			const auto [s, e] = *it;
			it                = m_coherent.erase(it);
			if (s < offset) {
				m_coherent.emplace(s, offset);
			}
			if (e > end) {
				m_coherent.emplace(end, e);
			}
		}
		if (coherent) {
			m_coherent.emplace(offset, end);
			std::fprintf(stderr, "GemBacking: direct memory 0x%llx +0x%llx (type %d) maps coherent (MTYPE %s)\n",
			             static_cast<unsigned long long>(offset), static_cast<unsigned long long>(size), type,
			             CoherentMtype() == AMDGPU_VM_MTYPE_RW ? "C_RW_S" : "CC");
		}
		return true;
	}

	// mtypeprotect of a mapped view: backing bytes [offset, offset + size) at `vaddr` take `type`, and the view's GPU
	// mapping is made again with that type's MTYPE when it is mapped for the GPU and the MTYPE changes.
	void RetypeView(uint64_t vaddr, uint64_t size, uint64_t offset, int type) {
		VaJournal::Scope va_journal_scope(VaJournal::tRetype);
		if (!SetMemoryType(offset, size, type)) {
			return;
		}
		bool gpu = false;
		{
			GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
			auto                        it = m_views.upper_bound(vaddr);
			if (it != m_views.begin()) {
				--it;
			}
			for (; it != m_views.end() && it->first < vaddr + size; ++it) {
				gpu = gpu || (it->second.gpu && it->first + it->second.size > vaddr);
			}
		}
		if (gpu) {
			BindView(vaddr, size, offset);
			MarkVaStale(); // KFD queues may hold the old translations
		}
	}

	// (bc250) A VA batch: the GEM_VAs this thread issues until EndVaBatch skip their TLB flush
	// (AMDGPU_VM_BC250_DEFER_TLB_FLUSH, a linux-cachyos-bc250 kernel patch), and EndVaBatch pays the one flush owed by
	// repeating the batch's last update without the flag (same handle, range and flags: the page tables do not change).
	// The AMM engine wraps a submission's consecutive map commands in one, so a pan's hundreds of tile commits and
	// releases cost one TLB flush and one gfx-ring VM flush per submission instead of one each. Off unless
	// KYTY_NATIVE_GPU_VA_BATCH=1, and only on a kernel that has the flag: its amdgpu module parameter
	// bc250_va_defer_tlb_flush exists and is 1. Any other kernel never gets the flag (bit 15 may mean something else
	// there); a kernel that still answers EINVAL turns batches off at the first update.
	// Live (common/liveFlags.h): KYTY_NATIVE_GPU_VA_BATCH can be switched while a game runs; it is looked at when a
	// batch begins (EndVaBatch only closes what BeginVaBatch opened). The kernel check below is made once.
	static bool VaBatchWanted() {
		static const Common::Live::Int want("KYTY_NATIVE_GPU_VA_BATCH", 0);
		if (want.Get() != 1) {
			return false;
		}
		static const bool on = [] {
			char  c = '0';
			FILE* f = std::fopen("/sys/module/amdgpu/parameters/bc250_va_defer_tlb_flush", "r");
			if (f != nullptr) {
				c = static_cast<char>(std::fgetc(f));
				std::fclose(f);
			}
			if (c != '1') {
				std::fprintf(stderr, "GemBacking: KYTY_NATIVE_GPU_VA_BATCH=1 but the kernel has no deferred TLB flush "
				                     "(amdgpu.bc250_va_defer_tlb_flush %s): every update flushes as before\n",
				             f != nullptr ? "is 0" : "is missing");
				return false;
			}
			return true;
		}();
		return on;
	}
	void BeginVaBatch() const {
		if (VaBatchWanted() && m_defer_support.load(std::memory_order_relaxed) >= 0) {
			t_va_defer = true;
		}
	}
	void EndVaBatch() const {
		if (!t_va_defer) {
			return;
		}
		t_va_defer = false;
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		if (!m_defer_owed) {
			return;
		}
		const DeferredOp last = m_defer_last;
		VaOp(last.op, last.handle, last.vaddr, last.offset, last.size, last.page_flags);
		if (m_defer_owed) { // the repeat failed: keep the VM safe with a flush another way
			MarkVaStale();
		}
		if (++m_defer_closes % 20000 == 1) {
			std::fprintf(stderr, "[va-batch] deferred updates %llu, closing flushes %llu\n",
			             static_cast<unsigned long long>(m_defer_ops), static_cast<unsigned long long>(m_defer_closes));
		}
	}

	// Removes every GPU mapping in [vaddr, vaddr + size) and forgets the views there (the caller has
	// already unmapped the CPU side).
	bool UnbindView(uint64_t vaddr, uint64_t size) {
		VaJournal::Scope va_journal_scope(VaJournal::tUnbind);
		if (size == 0) {
			return true;
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		const KeptWindows kept = KeptWindowsUnlocked(vaddr, size);
		EraseViewsUnlocked(vaddr, size);
		RemapKeptUnlocked(vaddr, size, kept);
		// With explicit sync the unmap does not wait for this VM's jobs, so a job still running on the range must not
		// fault (on this board a GPU VM fault halts the wave and the ring with it): the range goes PRT, which reads zeros
		// and drops writes, the way a PRT aperture's holes behave, and the next mapping there replaces it.
		if (m_va_explicit) {
            const bool strict=StrictPrtFence(vaddr,size);
            const bool accepted=VaOp(AMDGPU_VA_OP_REPLACE,0,vaddr,0,size,AMDGPU_VM_PAGE_PRT)==0;
            const bool ok=accepted && (!strict || CompletePrtFence("unbind",vaddr,size));
            MarkVaStale();
			if (InPrtNetUnlocked(vaddr, size)) {
				m_net_unmaps.fetch_add(1, std::memory_order_relaxed);
			}
			return ok;
		}
		// Without explicit sync the CLEAR waits for this VM's jobs; the holes of the apertures and of the net go back to PRT.
		const bool ok = VaOp(AMDGPU_VA_OP_CLEAR, 0, vaddr, 0, size) == 0;
		MarkVaStale();
		MapNetHolesUnlocked(vaddr, size, true);
		return ok;
	}

	// (superkeka 0d82c96d) The 2 MiB windows around the ends of a range about to be unmapped, when one GPU-mapped view
	// covers the whole window: amdgpu may then hold its mapping as one 2 MiB entry. On a kernel that clears the whole old
	// mapping on a partial unmap (upstream 8b899b15, 7.4-rc5, Cc stable) the kept part waits for its buffer's next update,
	// and a job still running on it faults; RemapKeptUnlocked maps the kept part again by itself first, so the split
	// writes it in the same ioctl. Our 0033 (amdgpu.bc250_prt_remainder=Y) keeps the remainders' PTEs, but not where
	// the window was one huge PDE: the split gives it a fresh page table block and the kept head stays unmapped
	// (2026-12-06, board1: GPU page fault on the kept head ms after the split, exit 70). Our 0040
	// (amdgpu.bc250_prt_remainder_huge=Y) writes that part again in the same GEM_VA, so there the remap is not needed;
	// on every other kernel it costs one GEM_VA per such split. KYTY_NATIVE_GPU_KEPT_REMAP (live): 1 on, 0 off,
	// unset: on unless the kernel has bc250_prt_remainder_huge=Y (read once at startup).
	struct KeptWindows {
		bool head = false; // the window holding vaddr, when vaddr is not 2 MiB aligned
		bool tail = false; // the window holding vaddr + size, when that is not 2 MiB aligned
	};
	static constexpr uint64_t kHugeEntry = 2ull << 20u;
	static bool KeptRemap() {
		static const Common::Live::Int want("KYTY_NATIVE_GPU_KEPT_REMAP", -1);
		const int v = want.Get();
		return v == 1 || (v != 0 && !KernelKeepsHugeRemainder());
	}
	KeptWindows KeptWindowsUnlocked(uint64_t vaddr, uint64_t size) const {
		KeptWindows k;
		if (!KeptRemap()) {
			return k;
		}
		const auto covered = [&](uint64_t window) {
			auto it = m_views.upper_bound(window);
			if (it == m_views.begin()) {
				return false;
			}
			--it;
			return it->second.gpu && it->first <= window && it->first + it->second.size >= window + kHugeEntry;
		};
		const uint64_t end = vaddr + size;
		k.head             = (vaddr & (kHugeEntry - 1)) != 0 && covered(vaddr & ~(kHugeEntry - 1));
		k.tail             = (end & (kHugeEntry - 1)) != 0 && covered(end & ~(kHugeEntry - 1));
		return k;
	}
	// Maps again, as BindView does, what the views still map of the windows KeptWindowsUnlocked found, outside the range.
	void RemapKeptUnlocked(uint64_t vaddr, uint64_t size, const KeptWindows& k) {
		const auto remap = [&](uint64_t lo, uint64_t hi) {
			auto it = m_views.upper_bound(lo);
			if (it != m_views.begin()) {
				--it;
			}
			for (; it != m_views.end() && it->first < hi; ++it) {
				const uint64_t vs = std::max(lo, it->first);
				const uint64_t ve = std::min(hi, it->first + it->second.size);
				if (vs >= ve || !it->second.gpu) {
					continue;
				}
				const uint64_t offset = it->second.offset + (vs - it->first);
				// A failed remap leaves the kept part unmapped once the unmap cuts the window: say so (the result was
				// dropped before 2026-12-14; huntyh, #33).
				bool remapped = true;
				ForEachBackingPiece(offset, ve - vs,
				                    [&](const Bo& bo, uint64_t, uint64_t inner, bool resident, bool carved, uint64_t done, uint64_t part) {
					                    const bool ok = carved ? VaOp(AMDGPU_VA_OP_REPLACE, bo.handle, vs + done, inner, part) == 0
					                                           : VaReplace(resident ? bo.handle : m_dummy.handle, vs + done, inner, offset + done, part) == 0;
					                    remapped = remapped && ok;
					                    return ok;
				                    });
				if (!remapped && m_kept_remap_failures.fetch_add(1, std::memory_order_relaxed) < 8) {
					std::fprintf(stderr, "GemBacking: 0x%llx (+0x%llx): the kept part of a 2 MiB window could NOT be mapped again before the unmap\n",
					             static_cast<unsigned long long>(vs), static_cast<unsigned long long>(ve - vs));
				}
				if (m_kept_remaps.fetch_add(1, std::memory_order_relaxed) < 4) {
					std::fprintf(stderr, "GemBacking: 0x%llx (+0x%llx) mapped again before an unmap cuts its 2 MiB window\n",
					             static_cast<unsigned long long>(vs), static_cast<unsigned long long>(ve - vs));
				}
			}
		};
		const uint64_t end = vaddr + size;
		if (k.head) {
			remap(vaddr & ~(kHugeEntry - 1), vaddr);
		}
		if (k.tail) {
			remap(end, (end & ~(kHugeEntry - 1)) + kHugeEntry);
		}
	}
	mutable std::atomic<uint64_t> m_kept_remaps {0}; // RemapKeptUnlocked's maps of kept parts
	mutable std::atomic<uint64_t> m_kept_remap_failures {0}; // of those, the ones a VA call refused

	// True when [vaddr, vaddr + size) lies in one PRT aperture, whose unmapped pages read zeros on the GPU.
	bool InPrtApertureUnlocked(uint64_t vaddr, uint64_t size) const {
		return std::any_of(m_prt.begin(), m_prt.end(),
		                   [&](const auto& a) { return a.second != 0 && vaddr >= a.first && vaddr + size <= a.first + a.second; });
	}
	// True when [vaddr, vaddr + size) lies in one window of the PRT net (InstallPrtNet), where every address nothing
	// maps reads zeros on the GPU. m_net is written once, before any other thread uses the backing.
	bool InPrtNetUnlocked(uint64_t vaddr, uint64_t size) const {
		return std::any_of(m_net.begin(), m_net.end(),
		                   [&](const auto& w) { return w.second != 0 && vaddr >= w.first && vaddr + size <= w.first + w.second; });
	}
	[[nodiscard]] bool InPrtNet(uint64_t vaddr, uint64_t size) const {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		return InPrtNetUnlocked(vaddr, size);
	}
	[[nodiscard]] bool PrtNetOn() const {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		return PrtNetOnUnlocked();
	}
	// Binds into a net hole that got a PRT pre-split, and unmaps that left PRT in the net, so far.
	[[nodiscard]] uint64_t NetPresplits() const { return m_net_presplits.load(std::memory_order_relaxed); }
	[[nodiscard]] uint64_t NetUnmaps() const { return m_net_unmaps.load(std::memory_order_relaxed); }

	// For tests: every GEM_VA this backing issues from now on is appended to *trace (nullptr stops it).
	struct VaTraceOp {
		uint32_t op;
		uint32_t handle;
		uint64_t vaddr;
		uint64_t size;
		uint32_t flags; // page flags, without the explicit-sync flag
	};
	void TraceVaOps(std::vector<VaTraceOp>* trace) {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		m_va_trace = trace;
	}
	// sceKernelSetPrtAperture (index 0-2): on PS5 the GPU reads zeros from, and drops writes to, the
	// pages of a PRT aperture that nothing is mapped at. Titles map sparse resources into one piece by
	// piece and clear them whole (My First Gran Turismo's track load), which here faulted and hung the
	// gfx ring. The holes get PRT mappings, which behave the same; guest mappings replace them
	// (REPLACE), and unbinding one gives the hole back. Inside the PRT net the holes are PRT with or
	// without an aperture: an aperture's removal leaves them so, and a new one there has nothing to map.
	void SetPrtAperture(int index, uint64_t vaddr, uint64_t size) {
		VaJournal::Scope va_journal_scope(VaJournal::tAperture);
		if (index < 0 || static_cast<size_t>(index) >= m_prt.size()) {
			return;
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		VaSync                      va_sync(*this);
		const auto old = m_prt[static_cast<size_t>(index)];
		m_prt[static_cast<size_t>(index)] = {vaddr, size};
		if (old.second != 0) {
			ForEachHoleUnlocked(old.first, old.second, [&](uint64_t start, uint64_t len) {
				ForEachOutsideNetUnlocked(start, len, [&](uint64_t s, uint64_t l) { VaOp(AMDGPU_VA_OP_CLEAR, 0, s, 0, l); });
			});
		}
		for (const auto& [start, len]: m_prt) {
			if (len != 0) {
				MapNetHolesUnlocked(start, len, false);
			}
		}
	}

	// Makes every block the CPU has written to resident. Promoted blocks are punched out of the
	// memfd, so SEEK_DATA only ever finds blocks that are not resident yet. Returns how many blocks
	// were promoted.
	uint32_t PromoteTouched() {
		VaJournal::Scope va_journal_scope(VaJournal::tTouch);
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		VaSync                      va_sync(*this);
		uint32_t promoted = 0;
		uint64_t pos      = 0;
		while (pos < m_size) {
			const off_t data = ::lseek(m_mem_fd, static_cast<off_t>(pos), SEEK_DATA);
			if (data < 0) {
				break;
			}
			const uint64_t index = static_cast<uint64_t>(data) / BlockSize();
			if (!m_blocks[index].resident && !m_blocks[index].code && PromoteBlockUnlocked(index)) {
				promoted++;
			}
			pos = (index + 1) * BlockSize();
		}
		return promoted;
	}

	// [vaddr, vaddr + size) as pieces of resident buffers, in guest order, for consumers that import the
	// buffers' dma-bufs (zero-copy presentation). Consecutive bytes of one buffer are one piece, so a
	// carved display buffer is a single piece of its VRAM buffer. False unless every byte is resident.
	struct DmabufPiece {
		int      fd;        // the buffer's dma-buf
		uint64_t bo_size;   // its size
		uint64_t bo_offset; // where the piece starts in it
		uint64_t len;
	};
	// KYTY_GEM_DMABUF_CACHE=1 (off by default; superkeka's 6068915c8, github.com/superkeka/KytyPS5-Native): every flip
	// asks for its display buffer, and a mapping call holds m_lock through its ioctls, so the last 16 answers are kept by
	// backing range, found through the mapping index without m_lock. An answer holds while no buffer was closed and no
	// carve made (m_dmabuf_gen; his clears at a carve only, this tree also demotes and moves blocks to exportable
	// buffers, which close the old dma-buf). Read once, logged once when on.
	static bool DmabufCacheOn() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_GEM_DMABUF_CACHE");
			const bool  r = v != nullptr && v[0] == '1';
			if (r) {
				std::fprintf(stderr, "GemBacking: KYTY_GEM_DMABUF_CACHE=1: display buffers' dma-buf pieces kept (16 answers)\n");
			}
			return r;
		}();
		return on;
	}
	bool DmabufPieces(uint64_t vaddr, uint64_t size, std::vector<DmabufPiece>& out) const {
		bool     one_range = false;
		uint64_t start     = 0;
		if (DmabufCacheOn() && size != 0) {
			const auto a = m_mapping_index.LookupDirect(vaddr);
			one_range    = a.backed && size <= a.end - vaddr;
			start        = a.backing + (vaddr - a.begin);
			if (one_range) {
				std::lock_guard<std::mutex> known(m_dmabuf_known_mutex);
				const uint64_t              gen = m_dmabuf_gen.load(std::memory_order_acquire);
				for (const auto& k: m_dmabuf_known) {
					if (k.gen == gen && k.start == start && k.size == size) {
						out = k.pieces;
						return true;
					}
				}
			}
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		out.clear();
		uint64_t covered = 0;
		uint64_t next    = vaddr;
		bool     ok      = true;
		ForEachViewOverlap(vaddr, size, [&](uint64_t, uint64_t guest, uint64_t backing, uint64_t len) {
			if (!ok || guest != next) {
				ok = false;
				return;
			}
			ok = ForEachBackingPiece(backing, len, [&](const Bo& bo, uint64_t bo_size, uint64_t inner, bool resident, bool, uint64_t, uint64_t part) {
				if (!resident || bo.dmabuf_fd < 0) {
					return false;
				}
				if (!out.empty() && out.back().fd == bo.dmabuf_fd && out.back().bo_offset + out.back().len == inner) {
					out.back().len += part;
				} else {
					out.push_back(DmabufPiece {bo.dmabuf_fd, bo_size, inner, part});
				}
				covered += part;
				next += part;
				return true;
			});
		});
		if (!ok || covered != size) {
			return false;
		}
		if (uint64_t b = 0; one_range && ResolveContiguousUnlocked(vaddr, size, &b) && b == start) {
			std::lock_guard<std::mutex> known(m_dmabuf_known_mutex);
			const uint64_t              gen = m_dmabuf_gen.load(std::memory_order_acquire);
			std::erase_if(m_dmabuf_known, [&](const DmabufKnown& k) { return k.gen != gen || (k.start == start && k.size == size); });
			if (m_dmabuf_known.size() >= kDmabufKnownMax) {
				m_dmabuf_known.erase(m_dmabuf_known.begin()); // the oldest
			}
			m_dmabuf_known.push_back({start, size, gen, out});
		}
		return true;
	}

	// Makes the blocks behind guest addresses [vaddr, vaddr + size) resident, through whichever views
	// cover them; addresses outside every view are ignored. Returns how many blocks were promoted.
	uint32_t PromoteGuestRange(uint64_t vaddr, uint64_t size) {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		VaSync                      va_sync(*this);
		uint32_t promoted = 0;
		ForEachViewOverlap(vaddr, size, [&](uint64_t, uint64_t, uint64_t backing, uint64_t len) {
			for (uint64_t index = backing / BlockSize(); index <= (backing + len - 1) / BlockSize(); index++) {
				if (!m_blocks[index].resident && !m_blocks[index].code && PromoteBlockUnlocked(index)) {
					promoted++;
				}
			}
		});
		return promoted;
	}

	// Whether every block behind guest addresses [vaddr, vaddr + size) is resident now (one with code never is, and is no miss): what
	// PromoteGuestRange's count does not say, since a block may have been resident before and a promotion can fail for lack of memory.
	[[nodiscard]] bool GuestRangeResident(uint64_t vaddr, uint64_t size) const {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		bool resident = true;
		ForEachViewOverlap(vaddr, size, [&](uint64_t, uint64_t, uint64_t backing, uint64_t len) {
			for (uint64_t index = backing / BlockSize(); index <= (backing + len - 1) / BlockSize(); index++) {
				resident = resident && (m_blocks[index].resident || m_blocks[index].code);
			}
		});
		return resident;
	}

	// Kyty (native upscaler): gives the RAM of the resident blocks wholly inside guest addresses [vaddr, vaddr + size)
	// back to the system while keeping their data, for guest memory the title will not use for a while (the
	// title's FSR3 working memory while HLX replaces FSR3). The data moves to the memfd, which the kernel pages
	// out to swap (MADV_PAGEOUT asks for that at once); every CPU view maps the memfd again, every GPU mapping the
	// dummy (a stray access reads garbage, never faults); the buffer is freed. PromoteGuestRange brings the data
	// back exactly (promotion copies a block's memfd data). Nothing on the GPU may be using the range. Blocks
	// with code or display-buffer carves stay. Returns the bytes given back.
	// `discard` (Kyty, KYTY_PRESENT_DCC_IMPORT=3: a display buffer's plain copy no longer used): the data is dropped
	// instead of kept, the memfd stays a hole; a later promotion brings zeros.
	uint64_t DemoteGuestRange(uint64_t vaddr, uint64_t size, bool discard = false) {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		VaSync                      va_sync(*this);
		std::vector<uint64_t>       indices;
		ForEachViewOverlap(vaddr, size, [&](uint64_t, uint64_t, uint64_t backing, uint64_t len) {
			const uint64_t first = (backing + BlockSize() - 1) / BlockSize();
			const uint64_t end   = (backing + len) / BlockSize();
			for (uint64_t index = first; index < end; index++) {
				if (std::find(indices.begin(), indices.end(), index) == indices.end()) {
					indices.push_back(index);
				}
			}
		});
		uint64_t released = 0;
		for (const uint64_t index: indices) {
			Block& block = m_blocks[index];
			if (!block.resident || block.code) {
				continue;
			}
			uint64_t uncarved = 0;
			ForEachUncarvedUnlocked(index * BlockSize(), block.size, [&](uint64_t, uint64_t len) { uncarved += len; });
			if (uncarved != block.size) {
				continue;
			}
			if (DemoteBlockUnlocked(index, discard)) {
				released += block.size;
			}
		}
		if (released != 0) {
			MarkVaStale(); // KFD queues may hold translations of the freed buffers
		}
		return released;
	}

	bool DemoteBlockUnlocked(uint64_t index, bool discard = false) {
		VaJournal::Scope va_journal_scope(VaJournal::tDemote);
		Block&         block = m_blocks[index];
		const uint64_t start = index * BlockSize();
		WinSettleBackingUnlocked(start, block.size);
		uint8_t*       from  = MapBoWhole(block.bo, block.size);
		if (from == nullptr) {
			return false;
		}
		// The data into the memfd, page by page, skipping pages that are all zeros (they stay holes: no RAM, no swap).
		constexpr uint64_t kPage = 4096;
		bool               ok    = true;
		for (uint64_t at = 0; at < block.size && ok && !discard; at += kPage) {
			const uint64_t* q    = reinterpret_cast<const uint64_t*>(from + at);
			bool            zero = true;
			for (uint64_t i = 0; i < kPage / 8 && zero; i++) {
				zero = q[i] == 0;
			}
			if (!zero) {
				ok = ::pwrite(m_mem_fd, from + at, kPage, static_cast<off_t>(start + at)) == static_cast<ssize_t>(kPage);
			}
		}
		::munmap(from, block.size);
		if (!ok) {
			std::fprintf(stderr, "GemBacking: demoting block %llu: memfd write failed: %s\n", static_cast<unsigned long long>(index),
			             std::strerror(errno));
			::fallocate(m_mem_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(start), static_cast<off_t>(block.size));
			return false;
		}
		// Every CPU mapping onto the memfd (the alias slot, then each view piece with its protection), every GPU
		// mapping onto the dummy.
		auto remap = [&](uint64_t addr, uint64_t len, int prot, uint64_t inner) {
			void* const dst = reinterpret_cast<void*>(addr);
			if (::mmap(dst, len, prot, MAP_SHARED | MAP_FIXED, m_mem_fd, static_cast<off_t>(start + inner)) != dst) {
				ok = false;
			}
		};
		ForEachUncarvedUnlocked(start, block.size, [&](uint64_t s, uint64_t len) {
			remap(reinterpret_cast<uint64_t>(m_alias + s), len, PROT_READ | PROT_WRITE, s - start);
		});
		std::optional<HostMaps>                       maps;
		std::vector<std::array<uint64_t, 3>>          gpu; // (guest address, offset in block, length)
		for (const auto& [view_addr, view]: ViewsOverlappingUnlocked(start, block.size)) {
			const uint64_t vs = std::max(view.offset, start);
			const uint64_t ve = std::min(view.offset + view.size, start + block.size);
			if (vs >= ve) {
				continue;
			}
			const uint64_t guest = view_addr + (vs - view.offset);
			if (!maps) {
				maps.emplace();
			}
			maps->ForEach(guest, ve - vs, [&](uint64_t s, uint64_t len, int prot) { remap(s, len, prot, vs - start + (s - guest)); });
			if (view.gpu) {
				gpu.push_back({guest, vs - start, ve - vs});
			}
		}
		if (!ok) {
			// A CPU view could not be moved: the regular promotion maps every view and the GPU onto a fresh copy of
			// the (intact) buffer, so the block stays consistent and resident.
			std::fprintf(stderr, "GemBacking: demoting block %llu: a view could not be remapped (%s); kept resident\n",
			             static_cast<unsigned long long>(index), std::strerror(errno));
			PromoteBlockUnlocked(index);
			return false;
		}
		for (const auto& g: gpu) {
			VaReplace(m_dummy.handle, g[0], g[1], start + g[1], g[2]);
		}
		const bool was_listed = !block.bo.always_valid;
		RetireBoUnlocked(block.bo);
		block.bo       = Bo {};
		block.resident = false;
		m_handles_gen.fetch_add(1, std::memory_order_release);
		if (was_listed) {
			m_listed_handles_gen.fetch_add(1, std::memory_order_release);
		}
		if (index < m_block_resident_count) {
			m_block_resident[index].store(0, std::memory_order_release); // (#61's AMM placement reads it lock-free)
		}
		m_resident_bytes -= block.size;
		::madvise(m_alias + start, block.size, MADV_PAGEOUT);
		return true;
	}

	// The presenter reads display buffers through dma-bufs, which an always-valid buffer cannot export:
	// the always-valid blocks behind guest addresses [vaddr, vaddr + size) move to ordinary buffers
	// (data copied, views and GPU mappings moved over), listed in every submission again. `idle` runs
	// first, without the lock, if any block has to move: the old buffers are freed, so it must leave
	// the GPU idle. Returns how many blocks moved. Carved bytes (CarveGuestRange) are exported already
	// and move nothing: a range wholly carved returns 0 without `idle`.
	template <typename Idle>
	uint32_t ExportGuestRange(uint64_t vaddr, uint64_t size, Idle&& idle) {
		VaJournal::Scope va_journal_scope(VaJournal::tExport);
		std::vector<uint64_t> indices;
		{
			GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
			ForEachViewOverlap(vaddr, size, [&](uint64_t, uint64_t, uint64_t backing, uint64_t len) {
				ForEachUncarvedUnlocked(backing, len, [&](uint64_t start, uint64_t part) {
					for (uint64_t index = start / BlockSize(); index <= (start + part - 1) / BlockSize(); index++) {
						if (m_blocks[index].resident && m_blocks[index].bo.always_valid) {
							indices.push_back(index);
						}
					}
				});
			});
		}
		if (indices.empty()) {
			return 0;
		}
		idle();
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		uint32_t                    moved = 0;
		for (const uint64_t index: indices) {
			if (m_blocks[index].resident && m_blocks[index].bo.always_valid && PromoteBlockUnlocked(index, true)) {
				moved++;
			}
		}
		return moved;
	}

	// True when `vaddr` lies in a view of this backing.
	[[nodiscard]] bool IsBacked(uint64_t vaddr) const {
		return m_mapping_index.Lookup(vaddr).backed;
	}

	// Kyty (KYTY_PRESENT_DCC_IMPORT=3): the backing offset of guest address `vaddr`, when it lies in a view.
	bool BackingOffsetOf(uint64_t vaddr, uint64_t* offset) {
		GemLockSite                 gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		bool                        found = false;
		ForEachViewOverlap(vaddr, 1, [&](uint64_t, uint64_t, uint64_t backing, uint64_t) {
			*offset = backing;
			found   = true;
		});
		return found;
	}

	// The same as the mapping index has it, without m_lock: false also for a view that is not published yet.
	[[nodiscard]] bool PublishedBackingOf(uint64_t vaddr, uint64_t* offset) const {
		const auto a = m_mapping_index.LookupDirect(vaddr);
		*offset      = a.backing + (vaddr - a.begin);
		return a.backed;
	}

	// True when `vaddr` is mapped into the GPU VM at all: a view of the backing or an external range.
	[[nodiscard]] bool IsGpuMapped(uint64_t vaddr) const {
		return m_mapping_index.Lookup(vaddr).mapped;
	}

	// True when the GPU may write `vaddr`: a view mapped into the GPU VM (its block must be made
	// resident before the write lands, or it goes to the dummy) or a writable external range. CPU
	// stacks and read-only ranges are not.
	[[nodiscard]] bool IsGpuWritable(uint64_t vaddr) const {
		return m_mapping_index.Lookup(vaddr).writable;
	}

	// IsGpuWritable, plus the range [*lo, *hi) holding `vaddr` that the answer holds for until
	// ViewsGeneration changes (lo == hi when `vaddr` is in no range).
	[[nodiscard]] bool GpuWritableRange(uint64_t vaddr, uint64_t* lo, uint64_t* hi) const {
		const auto range = m_mapping_index.Lookup(vaddr);
		*lo = range.begin;
		*hi = range.end;
		return range.writable;
	}

	// Copies up to `size` bytes of guest memory at `vaddr` (clipped to the view holding it) through
	// the alias, which is always readable whatever the guest's own protection. Returns the bytes
	// copied, 0 when `vaddr` is not backed.
	uint64_t ReadGuest(uint64_t vaddr, void* dst, uint64_t size) const {
		if (uint64_t lo = 0, hi = 0; LockfreeRead()) {
			if (const uint8_t* p = LockfreeView(vaddr, &lo, &hi); p != nullptr) {
				const uint64_t n = std::min(size, hi - vaddr);
				std::memcpy(dst, p + (vaddr - lo), n);
				return n;
			}
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		auto it = FindViewUnlocked(vaddr);
		if (it == m_views.end()) {
			return 0;
		}
		const uint64_t skip = vaddr - it->first;
		const uint64_t n    = std::min(size, it->second.size - skip);
		std::memcpy(dst, m_alias + it->second.offset + skip, n);
		return n;
	}

	// The view holding `vaddr` (superkeka's GuestViewRange, 6068915c8): its guest range [*lo, *hi) and where its first
	// byte is in the alias; nullptr when none. The alias stays mapped for the backing's life, so the pointer can be read
	// after the lock is dropped: it shows the memory as it is now (a view unmapped meanwhile shows what its backing holds
	// then, as a copy taken a moment later would). For readers that look up once per view and read in place (the scan).
	[[nodiscard]] const uint8_t* GuestViewRange(uint64_t vaddr, uint64_t* lo, uint64_t* hi) const {
		if (LockfreeRead()) {
			if (const uint8_t* p = LockfreeView(vaddr, lo, hi); p != nullptr) {
				return p;
			}
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		auto it = FindViewUnlocked(vaddr);
		if (it == m_views.end()) {
			return nullptr;
		}
		*lo = it->first;
		*hi = it->first + it->second.size;
		return m_alias + it->second.offset;
	}

	// ReadGuest without waiting: 0 when the lock is held elsewhere. For the PM4 translator, which must never wait on
	// this lock (its holder may be waiting on GPU work the translator still owes). Returns the bytes copied. *busy: it was held, so that
	// nothing is known of the address; false after a short read means that no view holds all of it, now or in a moment.
	uint64_t TryReadGuest(uint64_t vaddr, void* dst, uint64_t size, bool* busy = nullptr) const {
		if (busy != nullptr) {
			*busy = false;
		}
		if (uint64_t lo = 0, hi = 0; LockfreeRead()) {
			if (const uint8_t* p = LockfreeView(vaddr, &lo, &hi); p != nullptr) {
				const uint64_t n = std::min(size, hi - vaddr);
				std::memcpy(dst, p + (vaddr - lo), n);
				return n;
			}
		}
		GemLockSite gem_lock_site(__func__);
		std::unique_lock<TimedMutex> lock(m_lock, std::try_to_lock);
		if (!lock.owns_lock()) {
			if (busy != nullptr) {
				*busy = true;
			}
			return 0;
		}
		auto it = FindViewUnlocked(vaddr);
		if (it == m_views.end()) {
			return 0;
		}
		const uint64_t skip = vaddr - it->first;
		const uint64_t n    = std::min(size, it->second.size - skip);
		std::memcpy(dst, m_alias + it->second.offset + skip, n);
		return n;
	}

	// Copies `size` bytes to guest memory at `vaddr` (clipped to the view holding it) through the
	// alias, which is always writable whatever the guest's own protection. Returns the bytes copied.
	uint64_t WriteGuest(uint64_t vaddr, const void* src, uint64_t size) {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		auto it = FindViewUnlocked(vaddr);
		if (it == m_views.end()) {
			return 0;
		}
		const uint64_t skip = vaddr - it->first;
		const uint64_t n    = std::min(size, it->second.size - skip);
		std::memcpy(m_alias + it->second.offset + skip, src, n);
		return n;
	}

	// Where guest bytes [vaddr, vaddr + size) live in the alias, clipped to the view holding `vaddr`: *n bytes from the
	// result (nullptr, *n 0: not backed). For a writer that should not touch the guest's own mapping, so that mapping
	// never gets CPU page tables (and its unmap frees none: no TLB shootdown). The pointer stays valid while the guest
	// keeps the memory mapped; a promotion meanwhile write-protects the alias too, so a write then fails with EFAULT.
	uint8_t* AliasSpan(uint64_t vaddr, uint64_t size, uint64_t* n) const {
		*n = 0;
		if (uint64_t lo = 0, hi = 0; LockfreeRead()) {
			if (const uint8_t* p = LockfreeView(vaddr, &lo, &hi); p != nullptr) {
				*n = std::min(size, hi - vaddr);
				return const_cast<uint8_t*>(p) + (vaddr - lo);
			}
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		auto it = FindViewUnlocked(vaddr);
		if (it == m_views.end()) {
			return nullptr;
		}
		const uint64_t skip = vaddr - it->first;
		*n                  = std::min(size, it->second.size - skip);
		return m_alias + it->second.offset + skip;
	}

	// True (once) when the GPU has written into the dummy buffer since the last call, i.e. a
	// submission wrote to guest memory that was not resident; the dummy is cleared again. Call it
	// only while the GPU is idle.
	bool DummyWritten() {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		static const uint8_t kZero[65536] = {};
		bool written = false;
		for (uint64_t at = 0; at < BlockSize() && !written; at += sizeof(kZero)) {
			written = std::memcmp(m_dummy_cpu + at, kZero, sizeof(kZero)) != 0;
		}
		if (written) {
			std::memset(m_dummy_cpu, 0, BlockSize());
		}
		return written;
	}

	// Bumped whenever the set of views changes; a caller caching ViewRanges() refreshes on a change.
	[[nodiscard]] uint64_t ViewsGeneration() const { return m_mapping_index.Generation(); }

	// The guest address ranges [start, end) covered by views, sorted and merged.
	[[nodiscard]] std::vector<std::pair<uint64_t, uint64_t>> ViewRanges() const {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex>                lock(m_lock);
		std::vector<std::pair<uint64_t, uint64_t>> ranges;
		for (const auto& [vaddr, view]: m_views) {
			if (!ranges.empty() && ranges.back().second == vaddr) {
				ranges.back().second += view.size;
			} else {
				ranges.emplace_back(vaddr, vaddr + view.size);
			}
		}
		return ranges;
	}

	// The external (userptr) buffers: how many and how many bytes. Each submission revalidates their
	// pages, so their cost grows with the size, unlike the resident blocks.
	[[nodiscard]] std::pair<uint64_t, uint64_t> ExternalBuffers() const {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		uint64_t                    bytes = 0;
		for (const auto& [vaddr, ext]: m_external) {
			bytes += ext.end - vaddr;
		}
		return {m_external.size(), bytes};
	}

	[[nodiscard]] uint64_t ResidentBytes() const {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		return m_resident_bytes;
	}
	// Lock-free query of whether block `index` is currently resident in GTT.
	[[nodiscard]] bool IsBlockResident(uint64_t index) const {
		return index < m_block_resident_count && m_block_resident[index].load(std::memory_order_acquire) != 0;
	}
	[[nodiscard]] uint64_t BlockCount() const { return m_block_resident_count; }
	// Demotes an always-valid resident block back to a sparse hole in the memfd when no CPU/GPU view and
	// no display buffer carve overlaps it. Only safe for automatic (AMM) pool blocks that PhysicalMemory
	// confirmed are 100% free (non-AMM direct memory preserves its bytes across unmap/remap).
	bool DemoteBlockIfUnused(uint64_t index) {
		VaJournal::Scope            va_journal_scope(VaJournal::tDemote);
		GemLockSite                 gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		if (index >= m_blocks.size()) {
			return false;
		}
		Block& block = m_blocks[index];
		if (!block.resident || block.code || !block.bo.always_valid || block.bo.dmabuf_fd >= 0 || block.bo.kfd_handle != 0) {
			return false;
		}
		if (index < m_block_views.size() && !m_block_views[index].empty()) {
			return false;
		}
		const uint64_t start = index * BlockSize();
		if (CarveOverlapsUnlocked(start, block.size)) {
			return false;
		}
		::fallocate(m_mem_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(start),
		            static_cast<off_t>(block.size));
		if (::mmap(m_alias + start, block.size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, m_mem_fd,
		           static_cast<off_t>(start)) != m_alias + start) {
			std::fprintf(stderr, "GemBacking: demote remap of block %llu failed: %s\n",
			             static_cast<unsigned long long>(index), std::strerror(errno));
			return false;
		}
		MarkVaStale();
		RetireBoUnlocked(block.bo);
		block.bo       = Bo {};
		block.resident = false;
		m_handles_gen.fetch_add(1, std::memory_order_release);
		if (index < m_block_resident_count) {
			m_block_resident[index].store(0, std::memory_order_release);
		}
		m_resident_bytes -= block.size;
		m_demoted_blocks++;
		if (m_demoted_blocks <= 32 || (m_demoted_blocks % 16) == 0) {
			std::fprintf(stderr, "GemBacking: block %llu demoted (#%llu), %llu MiB of guest memory in GTT\n",
			             static_cast<unsigned long long>(index), static_cast<unsigned long long>(m_demoted_blocks),
			             static_cast<unsigned long long>(m_resident_bytes / (1024 * 1024)));
		}
		return true;
	}
	// Of ResidentBytes, what the CPU had written before each block moved (the rest the GPU may still
	// use: render targets and other GPU-only memory start out untouched).
	[[nodiscard]] uint64_t TouchedBytes() const {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		return m_touched_bytes;
	}

	// Binds a guest range that is NOT part of the memfd backing — flexible, program (code), runtime
	// or stack memory: committed anonymous host pages at guest VA == host VA — into this device's GPU
	// VM at its own address, by registering the range's host pages as a userptr GEM buffer and
	// mapping it there (REPLACE, so it is safe over whatever was mapped before). The caller maps the
	// host pages before the GPU can reach the range, so they are resident. `gpu_write` must match the
	// guest range's GPU protection: a range the GPU only reads — shader code is mapped r-x on the host
	// — is registered read-only, because amdgpu's userptr validation faults a write onto a read-only
	// host page and fails the whole submission (EPERM). Any overlapping prior external binding is
	// dropped first, so a remap of the same guest address just works. The CPU and Vulkan paths are
	// unaffected if this fails, so failures only log.
	bool BindExternal(uint64_t vaddr, uint64_t size, bool gpu_write) {
		if (vaddr == 0 || size == 0) {
			return false;
		}
		GemLockSite gem_lock_site(__func__);
		std::unique_lock<TimedMutex> lock(m_lock);
		VaSync                      va_sync(*this);
		const uint64_t              changes0 = VaChanges(); // KYTY_GEM_PENDING_INDEX (PendingFinishUnlocked)
		std::vector<GpuMappingIndex::Range> pending;
		ClearExternalRangeUnlocked(vaddr, size, pending);
		// A single guest range can hold sub-ranges the guest reprotected to execute-only or no-access
		// (seen in program memory: the shader is a readable slice, with an execute-only tail). A
		// userptr cannot fault in an unreadable page, which fails the whole submission, so register one
		// buffer per readable slice and skip the holes.
		// Executable slices are CPU instructions; shaders live in data. Each registered byte costs every
		// submission a page walk (ASTRO BOT's program text is most of its 267 MiB of userptr), so
		// they are left out unless KYTY_NATIVE_GPU_BIND_CODE=1.
		static const bool bind_code = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_BIND_CODE");
			return v != nullptr && v[0] == '1';
		}();
		bool any = false;
		ForEachReadableSubrange(vaddr, size, [&](uint64_t s, uint64_t sz, bool writable, bool executable) {
			if (executable && !bind_code) {
				return;
			}
			any = RegisterExternalUnlocked(s, sz, gpu_write && writable, pending) || any;
		});
        if (VmUnlockedWaitWanted() && m_va_syncobj && va_sync.on && m_va_point!=va_sync.start) {
            const uint64_t point=m_va_point;
            va_sync.on=false;
            for(const auto& range:pending) ReplaceMappingIndexUnlocked(GpuMappingIndex::Kind::External,range);
            lock.unlock();
            WaitVaPointUnlocked(point,vaddr,size);
            return any;
        }
		// KYTY_GEM_PENDING_INDEX: published once the update landed, the wait without m_lock (or at the scope's end).
		if (PendingIndexOn() && PendingFinishUnlocked(va_sync, lock, GpuMappingIndex::Kind::External, pending, changes0)) {
			return any;
		}
        va_sync.Finish();
        for (const auto& range: pending) {
			ReplaceMappingIndexUnlocked(GpuMappingIndex::Kind::External, range);
		}
		return any;
	}

	// A buffer of its own at [vaddr, vaddr + size), for the CPU (read-write, over whatever is mapped there) and for
	// the GPU: an always-valid buffer, so it is resident from this call on without a submission listing it, and the
	// page-table update has landed when the call returns. For memory a KFD queue must reach at once (the patched
	// shaders' arena): a userptr range's pages are bound only by the next CS job that lists it, and a KFD queue's
	// dispatch may come first (Ghost of Yotei: VM fault on the arena's first page, VMID 8). False when blocks are not
	// always-valid buffers (KFD memory, or KYTY_NATIVE_GPU_ALWAYS_VALID off); the buffer stays for the process's life.
	bool BindOwnBuffer(uint64_t vaddr, uint64_t size) {
		constexpr uint64_t k2M = 2ull << 20u;
		if (vaddr == 0 || size == 0 || (vaddr & (k2M - 1)) != 0 || (size & (k2M - 1)) != 0) {
			return false;
		}
		GemLockSite gem_lock_site(__func__);
		std::unique_lock<TimedMutex> lock(m_lock);
		if (!AlwaysValidWanted() || m_kfd_memory) {
			return false;
		}
		VaSync va_sync(*this);
		Bo     bo;
		if (!CreateBlockBo(size, &bo)) {
			return false;
		}
		bool over_prt = false;
		if (!bo.always_valid || !PreSplitNetUnlocked(vaddr, size, over_prt) ||
		    ReplaceBufferPieceUnlocked(bo.handle, vaddr, 0, size, kRwxPageFlags, true) != 0) {
			CloseBo(bo);
			return false;
		}
		if (!MapBoPiece(bo, size, 0, size, PROT_READ | PROT_WRITE, reinterpret_cast<void*>(vaddr))) {
			std::fprintf(stderr, "GemBacking: own buffer at 0x%llx: CPU mapping failed: %s\n", static_cast<unsigned long long>(vaddr), std::strerror(errno));
			MapNetHolesUnlocked(vaddr, size, false);
			CloseBo(bo);
			return false;
		}
		if (over_prt) {
			MarkVaStale(); // a KFD queue may hold the PRT translations (zeros) of the hole
		}
		va_sync.Finish();
		ReplaceMappingIndexUnlocked(GpuMappingIndex::Kind::External, {vaddr, vaddr + size, false});
		m_own.push_back(bo);
		return true;
	}

	// Removes the external GPU binding(s) in [vaddr, vaddr + size) and closes the buffers they wholly
	// freed. A VA with no external binding (direct or pooled memory, or an already-unmapped range) is
	// left untouched, so this is a safe no-op on the chunk-backed ranges that flow through the same
	// GPU-range unmap hook.
	bool UnbindExternal(uint64_t vaddr, uint64_t size) {
		if (size == 0) {
			return true;
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		std::vector<GpuMappingIndex::Range> pending;
		ClearExternalRangeUnlocked(vaddr, size, pending);
		MapNetHolesUnlocked(vaddr, size, false); // CloseExternal left the net's holes PRT
		for (const auto& range: pending) {
			ReplaceMappingIndexUnlocked(GpuMappingIndex::Kind::External, range);
		}
		return true;
	}

	// The DRM file whose GPU VM holds the bindings; command submission must use the same file.
	[[nodiscard]] int DrmFd() const { return m_drm_fd; }
	// The KFD process of this VM: with KYTY_NATIVE_GPU_KFD_MEMORY its blocks are KFD buffers, and KFD
	// user-mode queues (KYTY_NATIVE_GPU_KFD_QUEUES) run in it. -1 / 0 when neither is on.
	[[nodiscard]] int      KfdFd() const { return m_kfd_fd; }
	// KFD queues run in this VM: buffers moved off are freed after a KFD TLB flush (ReleaseRetired).
	void SetKfdQueuesUsed() { m_kfd_queues_used.store(true, std::memory_order_release); }

	// How many times a GPU mapping the GPU may have cached was removed or replaced (FlushKfdTlb). A new
	// mapping of an address nothing mapped needs no flush, and that is most of a title's mapping;
	// counting every GEM_VA flushed (and with it preempted every KFD queue) all the time.
	[[nodiscard]] uint64_t VaChanges() const { return m_va_changes.load(std::memory_order_acquire); }
    void MarkVaStale() const {
        m_va_changes.fetch_add(1, std::memory_order_release);
        if (Win() != nullptr && m_win_gpu_queued.load(std::memory_order_acquire) != 0) {
            m_win_stale_pending.store(true, std::memory_order_release); // KYTY_AMM_WINMAP: again after the batch
        }
    }
	// How many GEM_VAs the kernel has taken: moves with every page-table update this process asks for, a new mapping of
	// an empty address included, once its ioctl returned (an update counted here is one a live VM flush covers).
	[[nodiscard]] uint64_t VaIssued() const { return m_va_issued.load(std::memory_order_acquire); }

	// (bc250) AMDGPU_VM_OP_BC250_FLUSH (linux-cachyos-bc250 0036): every page-table update of this VM issued so far
	// lands (the kernel waits up to `timeout_ms` for those still in flight; never for a job of the VM) and the TLBs of
	// the VMIDs the VM holds are invalidated through MMIO, so GPU work that is running now (a stream's head job, whose
	// chain grows while the ring runs it) translates through the new page tables from then on: no job of its own, and
	// none of the drain, VM flush and resume a new job brings. `kfd`: KFD's VMIDs of this process as well. 0 or -errno
	// (-EOPNOTSUPP: a kernel without it or amdgpu.bc250_vm_flush=0; -ETIMEDOUT; -EBUSY during a reset); `out` the
	// kernel's report: bits 15:0 the gfx-hub VMIDs, 31:16 the KFD ones, bit 62 credited, bit 63 waited.
	static constexpr uint32_t kVmOpBc250Flush        = 0xbc25;
	static constexpr uint64_t kVmFlushOutCredited    = 1ull << 62u;
	static constexpr uint64_t kVmFlushOutWaited      = 1ull << 63u;
	// KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP (off by default; SAROS turns it on in title-defaults/PPSA07631.json): after a mapping change the kernel lets the update land and invalidates
	// the TLBs of the VM's gfx and KFD VMIDs (LiveVmFlush), so KFD work that is already queued translates through the new
	// page tables, as on the PS5. Without it the KFD VMIDs are invalidated only at a KFD submission.
	// =1: the KFD VMIDs only while KFD work is queued or being submitted; otherwise the next KFD submission pays theirs
	// (PayOwedFlush) and the call invalidates the gfx VMIDs alone.
	// =2: after every mapping change, whatever the queues hold.
	static int KfdFlushOnMapMode() {
		static const int mode = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP");
			return v == nullptr || v[0] == '\0' || v[0] == '0' ? 0 : (v[0] == '2' ? 2 : 1);
		}();
		return mode;
	}
	static bool KfdFlushOnMap() { return KfdFlushOnMapMode() != 0; }
	// VaChanges() a flush after a mapping change has covered on the KFD VMIDs: a KFD submission needs no flush of its
	// own up to it.
	[[nodiscard]] uint64_t KfdFlushedChanges() const { return m_kfd_flushed_changes.load(std::memory_order_acquire); }
	struct FlushMapStats {
		std::atomic<uint64_t> calls {0}, fails {0}, retries {0}, skipped {0}, paid {0}, ns {0}, max_ns {0}, last_report {0};
	};
	static FlushMapStats& FlushStats() {
		static FlushMapStats st;
		return st;
	}
	// After a mapping change whose last update is timeline point `point`. True: the kernel let every update submitted
	// so far land and invalidated the VMIDs (the caller need not wait for `point` itself). False: nothing is queued on
	// the KFD queues, so the flush is owed to the next KFD submission, or it failed.
	bool AfterMap(uint64_t point, uint32_t first_ms = 8) const {
		if (m_live_flush.load(std::memory_order_relaxed) < 0) {
			return false; // a kernel without the op: as with the switch off
		}
		m_flush_owed.store(true);
		if (KfdFlushOnMapMode() == 1 && !KfdBusy::Busy()) {
			// Nothing queued on the KFD queues: their VMIDs wait for the next KFD submission (the flag stays). The gfx
			// VMIDs do not: the streamed gfx chain runs on, and a label it writes through a stale translation is lost
			// (SAROS: the KFD queue then waits for that label for good, and draws flash).
			FlushStats().skipped.fetch_add(1, std::memory_order_relaxed);
			return FlushAfterMap(point, first_ms, true, false);
		}
		m_flush_owed.store(false);
		return FlushAfterMap(point, first_ms, true);
	}
	// Before a KFD submission (KfdBusy::submitting raised): the flush mapping changes left while nothing was queued.
	void PayOwedFlush() const {
		if (m_live_flush.load(std::memory_order_relaxed) >= 0 && m_flush_owed.load() && m_flush_owed.exchange(false)) {
			FlushStats().paid.fetch_add(1, std::memory_order_relaxed);
			FlushAfterMap(m_va_deferred.load(std::memory_order_acquire), 8, false);
		}
	}
	bool FlushAfterMap(uint64_t point, uint32_t first_ms, bool observe, bool kfd = true) const {
		FlushMapStats& st      = FlushStats();
		uint64_t       out     = 0;
		const uint64_t changes = VaChanges();
		struct timespec t0 {}, t1 {};
		clock_gettime(CLOCK_MONOTONIC, &t0);
		int r = LiveVmFlush(first_ms, kfd, &out);
		if (r == -ETIMEDOUT) {
			// The updates in flight took longer: once more with room, so no mapping change goes without.
			r = LiveVmFlush(100, kfd, &out);
			const uint64_t k = st.retries.fetch_add(1, std::memory_order_relaxed) + 1;
			if (k <= 8 || (k & (k - 1)) == 0) {
				std::fprintf(stderr, "GemBacking: flush after a mapping change timed out, retry %llu %s (%d)\n", static_cast<unsigned long long>(k),
				             r == 0 ? "done" : "FAILED", r);
			}
		}
		clock_gettime(CLOCK_MONOTONIC, &t1);
		const auto     ns = static_cast<uint64_t>(std::max<int64_t>(0, (t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec)));
		const uint64_t n  = st.calls.fetch_add(1, std::memory_order_relaxed) + 1;
		st.ns.fetch_add(ns, std::memory_order_relaxed);
		for (uint64_t cur = st.max_ns.load(std::memory_order_relaxed); cur < ns && !st.max_ns.compare_exchange_weak(cur, ns, std::memory_order_relaxed);) {
		}
		if (r == 0) {
			if (((out >> 16u) & 0xffffu) != 0) {
				for (uint64_t cur = m_kfd_flushed_changes.load(std::memory_order_relaxed);
				     cur < changes && !m_kfd_flushed_changes.compare_exchange_weak(cur, changes, std::memory_order_release, std::memory_order_relaxed);) {
				}
			}
			if (point != 0) {
				NoteVaLanded(point);
				if (observe) {
					ObserveVaCompletion(point);
				}
			}
		} else {
			m_flush_owed.store(true);
			if (st.fails.fetch_add(1, std::memory_order_relaxed) < 8) {
				std::fprintf(stderr, "GemBacking: flush after a mapping change FAILED (%d), call %llu\n", r, static_cast<unsigned long long>(n));
			}
		}
		const uint64_t now  = static_cast<uint64_t>(t1.tv_sec) * 1000000000ull + static_cast<uint64_t>(t1.tv_nsec);
		uint64_t       last = st.last_report.load(std::memory_order_relaxed);
		if (now - last > 10000000000ull && st.last_report.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
			const uint64_t total = st.ns.load(std::memory_order_relaxed);
			std::fprintf(stderr,
			             "GemBacking: flush after mapping changes (KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP=%d): %llu calls, %.1f ms in all (%.1f us each, longest %.0f us), "
			             "%llu of them for the gfx VMIDs only (no KFD work queued), %llu paid at a KFD submission, %llu retries, %llu failed, gfx VMIDs 0x%04llx, KFD VMIDs 0x%04llx\n",
			             KfdFlushOnMapMode(), static_cast<unsigned long long>(n), static_cast<double>(total) / 1e6, static_cast<double>(total) / 1e3 / static_cast<double>(n),
			             static_cast<double>(st.max_ns.load(std::memory_order_relaxed)) / 1e3, static_cast<unsigned long long>(st.skipped.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(st.paid.load(std::memory_order_relaxed)), static_cast<unsigned long long>(st.retries.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(st.fails.load(std::memory_order_relaxed)), static_cast<unsigned long long>(out & 0xffffu),
			             static_cast<unsigned long long>((out >> 16u) & 0xffffu));
		}
		return r == 0;
	}
	int LiveVmFlush(uint32_t timeout_ms, bool kfd = false, uint64_t* out = nullptr) const {
		const Common::DipRecorder::Scope dip(Common::DipRecorder::Kind::Flush, 200);
		if (out != nullptr) {
			*out = 0;
		}
		if (m_live_flush.load(std::memory_order_relaxed) < 0) {
			return -EOPNOTSUPP;
		}
		union drm_amdgpu_vm vm;
		std::memset(&vm, 0, sizeof(vm));
		vm.in.op    = kVmOpBc250Flush;
		vm.in.flags = (std::clamp<uint32_t>(timeout_ms, 1u, 0xffffu) << 16u) | (kfd ? 1u : 0u);
		struct timespec t0 {}, t1 {};
		clock_gettime(CLOCK_MONOTONIC, &t0);
		const int r = Ioctl(DRM_IOCTL_AMDGPU_VM, &vm);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		const auto ns = static_cast<uint64_t>(std::max<int64_t>(0, (t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec)));
		if (r == -EOPNOTSUPP || ((r == -EINVAL || r == -ENOTTY) && m_live_flush.load(std::memory_order_relaxed) == 0)) {
			// 0036-bc250-vm-live-flush returns -EOPNOTSUPP when amdgpu.bc250_vm_flush=0 or on non-BC-250
			// GPUs, and older kernels without the op return -EINVAL or -ENOTTY. Latch -1 once for the
			// rest of the process (even if amdgpu.bc250_vm_flush is later re-enabled via sysfs) while
			// keeping transient -ETIMEDOUT and -EBUSY unlatched.
			if (m_live_flush.exchange(-1, std::memory_order_relaxed) >= 0) {
				std::fprintf(stderr, "GemBacking: live VM flush unavailable (%s): streams end at page-table updates\n", std::strerror(-r));
			}
			return -EOPNOTSUPP;
		}
		const uint64_t flags = r == 0 ? vm.out.flags : 0;
		const auto     raise = [ns](std::atomic<uint64_t>& max) {
			uint64_t cur = max.load(std::memory_order_relaxed);
			while (cur < ns && !max.compare_exchange_weak(cur, ns, std::memory_order_relaxed)) {
			}
		};
		m_lf_calls.fetch_add(1, std::memory_order_relaxed);
		m_lf_ns.fetch_add(ns, std::memory_order_relaxed);
		raise(m_lf_max_ns);
		if (r == 0) {
			const bool waited = (flags & kVmFlushOutWaited) != 0;
			(waited ? m_lf_ns_waited : m_lf_ns_immediate).fetch_add(ns, std::memory_order_relaxed);
			raise(waited ? m_lf_max_waited_ns : m_lf_max_immediate_ns);
			m_lf_waited.fetch_add(waited ? 1u : 0u, std::memory_order_relaxed);
			m_lf_credited.fetch_add((flags & kVmFlushOutCredited) != 0 ? 1u : 0u, std::memory_order_relaxed);
			m_lf_vmids.fetch_or(flags & 0xffffffffull, std::memory_order_relaxed);
			if (m_live_flush.exchange(1, std::memory_order_relaxed) == 0) {
				std::fprintf(stderr, "GemBacking: live VM flush on (AMDGPU_VM_OP_BC250_FLUSH): gfx VMIDs 0x%04llx, KFD VMIDs 0x%04llx, %s, %.1f us\n",
				             static_cast<unsigned long long>(flags & 0xffffu), static_cast<unsigned long long>((flags >> 16u) & 0xffffu),
				             (flags & kVmFlushOutCredited) != 0 ? "credited" : "not credited", static_cast<double>(ns) / 1e3);
			}
		} else {
			(r == -ETIMEDOUT ? m_lf_timeouts : m_lf_failed).fetch_add(1, std::memory_order_relaxed);
			if (m_lf_errors_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
				std::fprintf(stderr, "GemBacking: live VM flush failed: %s after %.1f ms\n", std::strerror(-r), static_cast<double>(ns) / 1e6);
			}
		}
		if (out != nullptr) {
			*out = flags;
		}
		return r;
	}
	// Since the last call: live VM flushes, those that waited for updates in flight, those the kernel credited,
	// timeouts, other failures, time in the ioctl (sum and longest, ns), and the VMIDs they invalidated (bits as above);
	// the successful calls' time (sum and longest) split into those that waited and those that did not.
	struct LiveFlushStats {
		uint64_t calls = 0, waited = 0, credited = 0, timeouts = 0, failed = 0, ns = 0, max_ns = 0, vmids = 0;
		uint64_t ns_waited = 0, max_waited_ns = 0, ns_immediate = 0, max_immediate_ns = 0;
	};
	LiveFlushStats TakeLiveFlushStats() const {
		LiveFlushStats s;
		s.calls    = m_lf_calls.exchange(0, std::memory_order_relaxed);
		s.waited   = m_lf_waited.exchange(0, std::memory_order_relaxed);
		s.credited = m_lf_credited.exchange(0, std::memory_order_relaxed);
		s.timeouts = m_lf_timeouts.exchange(0, std::memory_order_relaxed);
		s.failed   = m_lf_failed.exchange(0, std::memory_order_relaxed);
		s.ns       = m_lf_ns.exchange(0, std::memory_order_relaxed);
		s.max_ns   = m_lf_max_ns.exchange(0, std::memory_order_relaxed);
		s.vmids    = m_lf_vmids.exchange(0, std::memory_order_relaxed);
		s.ns_waited        = m_lf_ns_waited.exchange(0, std::memory_order_relaxed);
		s.max_waited_ns    = m_lf_max_waited_ns.exchange(0, std::memory_order_relaxed);
		s.ns_immediate     = m_lf_ns_immediate.exchange(0, std::memory_order_relaxed);
		s.max_immediate_ns = m_lf_max_immediate_ns.exchange(0, std::memory_order_relaxed);
		return s;
	}
	// -1: the kernel has no live VM flush; 0: not tried yet; 1: it answered.
	[[nodiscard]] int LiveVmFlushState() const { return m_live_flush.load(std::memory_order_relaxed); }
    static bool VmCompletionWanted() {
        static const bool enabled=[] {const char* v=std::getenv("KYTY_NATIVE_GPU_VM_COMPLETION");return v && v[0]=='1';}();
        return enabled;
    }
    static bool VmUnlockedWaitWanted() {
        static const bool enabled=[] {const char* v=std::getenv("KYTY_NATIVE_GPU_VM_UNLOCKED_WAIT");return v && v[0]=='1';}();
        return VmCompletionWanted() && enabled;
    }
    // Called after the mapping writer releases m_lock. Wait for the accepted
    // point of this particular transaction, not a later unrelated mapping.
    // Keep counters independent of the lock-protected legacy wait diagnostics.
    void WaitVaPointUnlocked(uint64_t point,uint64_t addr,uint64_t size) const {
        const uint32_t handle=m_va_syncobj;
        struct timespec now {};
        clock_gettime(CLOCK_MONOTONIC,&now);
        const int64_t start=int64_t(now.tv_sec)*1000000000+now.tv_nsec;
        struct drm_syncobj_timeline_wait w {};
        w.handles=reinterpret_cast<uintptr_t>(&handle);
        w.points=reinterpret_cast<uintptr_t>(&point);
        w.timeout_nsec=start+50000000;
        w.count_handles=1;
        w.flags=DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL|DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
        const int r=Ioctl(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT,&w);
        const auto count=m_unlocked_waits.fetch_add(1,std::memory_order_relaxed)+1;
        if(!r)ObserveVaCompletion(point);
        else {
            if(m_vm_completion.Delay(point))MarkVaStale();
            std::fprintf(stderr,"VM_UNLOCKED_TIMEOUT point=%llu va=0x%llx size=0x%llx err=%d count=%llu\n",
                (unsigned long long)point,(unsigned long long)addr,(unsigned long long)size,r,(unsigned long long)count);
        }
        if(count==1 || count%10000==0)std::fprintf(stderr,"VM_UNLOCKED_WAIT count=%llu\n",(unsigned long long)count);
    }
    void ObserveVaCompletion(uint64_t point) const {
        VaJournal::Landed(point, 0);
        if(!VmCompletionWanted())return;
        if(m_vm_completion.Complete(point)) {
            MarkVaStale();
            std::fprintf(stderr,"VM_COMPLETION acknowledged=%llu invalidate_again=1\n",(unsigned long long)point);
        }
        m_mapping_index.Confirm(point);
    }
    // No backing lock or blocking GPU wait on the submission thread. Query
    // only while a previously timed-out update has not been acknowledged.
    void RefreshVaCompletion() const {
        if(!VmCompletionWanted() || !m_va_syncobj || !m_vm_completion.HasDelayed())return;
        const uint32_t handle=m_va_syncobj;
        uint64_t point=0;
        struct drm_syncobj_timeline_array q {};
        q.handles=reinterpret_cast<uintptr_t>(&handle);
        q.points=reinterpret_cast<uintptr_t>(&point);
        q.count_handles=1;
        if(Ioctl(DRM_IOCTL_SYNCOBJ_QUERY,&q)==0)ObserveVaCompletion(point);
    }
    bool HasDelayedVaCompletion() const {
        return VmCompletionWanted() && m_vm_completion.HasDelayed();
    }

	// A buffer whose GPU mappings moved elsewhere is freed only once KFD queues no longer translate to it. A CS job
	// can not reach it (freeing an always-valid buffer syncs to every submission of the VM), but a KFD queue keeps its
	// TLB entries until the next KFD TLB flush (FlushKfdTlb, the submitter's flush before a KFD submission), and with
	// explicit-sync page-table updates nothing else delays the free: an ACB still running could write through them
	// into freed pages. The submitter calls ReleaseRetired after each flush
	// with the VaChanges it covered; without KFD queues the buffer is freed at once.
	// It never waits for m_lock (held across a GEM_VA, which can wait for the GPU work this submission is part of, see
	// CreatedHandles): a later flush frees what this one could not.
	[[nodiscard]] bool HasRetired() const { return m_has_retired.load(std::memory_order_acquire); }

	void ReleaseRetired(uint64_t flushed_changes) {
		VaJournal::Scope va_journal_scope(VaJournal::tRelease);
		GemLockSite gem_lock_site(__func__);
		std::unique_lock<TimedMutex> lock(m_lock, std::try_to_lock);
		if (!lock.owns_lock()) {
			return;
		}
		// (GPU-VA lifetime guard) A retired buffer is closed once a flush covered its VA changes, but the
		// GPU can still execute submissions that reference it: the stream runs ahead of what the CP has
		// entered, and a KFD queue's TLB keeps stale entries until its next flush. PPSA38500's loading
		// phase hit a page fault on a retired buffer's range (exit 70, fault 0xc043d8f4000) where the
		// close preceded the fault by ~1.4 s. KYTY_NATIVE_GPU_RELEASE_GRACE_MS (default 0 = off) holds
		// retired buffers alive for that many more milliseconds before their handles actually close.
		static const Common::Live::Int release_grace("KYTY_NATIVE_GPU_RELEASE_GRACE_MS", 0);
		const int64_t grace_ms = release_grace.Get();
		timespec      now_ts {};
		clock_gettime(CLOCK_MONOTONIC, &now_ts);
		const int64_t now_ms = int64_t(now_ts.tv_sec) * 1000 + now_ts.tv_nsec / 1000000;
		std::erase_if(m_retired, [&](auto& r) {
			if (r.first > flushed_changes) {
				return false;
			}
			if (grace_ms > 0) {
				m_retired_grace.push_back({now_ms + grace_ms, r.second});
				return true;
			}
			CloseBo(r.second);
			return true;
		});
		if (!m_retired_grace.empty()) {
			std::erase_if(m_retired_grace, [&](auto& g) {
				if (g.deadline_ms <= now_ms) {
					CloseBo(g.bo);
					return true;
				}
				return false;
			});
		}
		m_has_retired.store(!m_retired.empty() || !m_retired_grace.empty(), std::memory_order_release);
	}

	// KFD queues reach the VM through the KFD VMIDs' TLBs, which a render-node GEM_VA change does not
	// flush: a CS flushes its own job's VMID, and nothing runs for a KFD queue (kfd_probe avremap: a
	// KFD write after a REPLACE, or a CLEAR and MAP, landed in the previous buffer half the time). A KFD
	// map ioctl ends in a flush of the process's VMID (the BC-250's patched amdgpu: by VMID without
	// HWS, a runlist rebuild with it), even for a buffer already mapped, so a small KFD buffer is
	// mapped again. No unmap: that waits for every fence of the VM, a CS job among them, and one
	// waiting on the GPU for the KFD work this flush comes before never finishes. False without the
	// KFD process.
	bool FlushKfdTlb() {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		if (m_kfd_fd < 0 || (m_tlb_bo.kfd_handle == 0 && !CreateKfdBo(4096, &m_tlb_bo))) {
			return false;
		}
		struct kfd_ioctl_map_memory_to_gpu_args mp {};
		mp.handle               = m_tlb_bo.kfd_handle;
		mp.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&m_kfd_gpu);
		mp.n_devices            = 1;
		struct timespec t0 {}, t1 {};
		clock_gettime(CLOCK_MONOTONIC, &t0);
		const bool ok = KfdIoctl(AMDKFD_IOC_MAP_MEMORY_TO_GPU, &mp) == 0;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		VaJournal::TlbFlush(ok, VaChanges(), static_cast<uint64_t>((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec)));
		return ok;
	}
	[[nodiscard]] uint32_t KfdGpuId() const { return m_kfd_gpu; }

	// A KFD buffer for someone else's use (the submitter's IB buffer with KFD queues): imported into
	// DrmFd() as `*handle`, CPU-mappable through `*dmabuf_fd`, and at `*kfd_va` in the GPU VM, where KFD
	// keeps it valid. `uncached`: uncached on the GPU, like a render-node IB buffer. False without KFD
	// memory. FreeKfdBuffer undoes it.
	bool CreateKfdBuffer(uint64_t size, bool uncached, uint32_t* handle, int* dmabuf_fd, uint64_t* kfd_va, uint64_t* kfd_handle) {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		Bo                          bo;
		if (m_kfd_fd < 0 ||
		    !CreateKfdBo(size, &bo, uncached ? KFD_IOC_ALLOC_MEM_FLAGS_UNCACHED | KFD_IOC_ALLOC_MEM_FLAGS_COHERENT : 0u, kfd_va)) {
			return false;
		}
		*handle     = bo.handle;
		*dmabuf_fd  = bo.dmabuf_fd;
		*kfd_handle = bo.kfd_handle;
		return true;
	}
	void FreeKfdBuffer(uint32_t handle, int dmabuf_fd, uint64_t kfd_handle) const {
		Bo bo;
		bo.handle     = handle;
		bo.dmabuf_fd  = dmabuf_fd;
		bo.kfd_handle = kfd_handle;
		CloseBo(bo);
	}

	// Every GEM buffer a submission must list as resident: the resident blocks (unless always valid),
	// the dummy, the external ranges and the carves (never always valid: an always-valid buffer cannot be
	// exported for the display, so each submission validates them). Grows as blocks are promoted.
	// While another thread holds m_lock (a GEM_VA can wait in the kernel for the GPU work that maps
	// the old range, and that work may be waiting for the very submission asking here: My First Gran
	// Turismo deadlocked so), the last list is returned. A block promoted meanwhile is listed by the
	// next submission; always-valid blocks are never listed.
	// KYTY_NATIVE_GPU_HANDLES_CACHE=1 (superkeka#67, txjc; live on this branch, read once on etisare's dev): the last
	// list is returned while m_handles_gen is unchanged (no block, carve or external buffer came or went), without a
	// scan or m_lock, and the contended path may return an empty last list. Unset or 0 (erewego: opt-in until it has
	// more game tests): every call scans as before #67 and the contended path returns only a non-empty list (the
	// generation is still counted, nothing reads it).
	static bool HandlesCacheOn() {
		static const Common::Live::Int cache("KYTY_NATIVE_GPU_HANDLES_CACHE", 0);
		return cache.Get() != 0;
	}
	// Lock-free generation counter bumped whenever the BO set returned by CreatedHandles() changes:
	// non-always-valid blocks, carves, and DRM userptr external ranges. Always-valid blocks and KFD
	// userptrs (handle == 0) are excluded because CreatedHandles() omits them.
	[[nodiscard]] uint64_t ListedHandlesGen() const { return m_listed_handles_gen.load(std::memory_order_acquire); }
	[[nodiscard]] std::vector<uint32_t> CreatedHandles() const {
		const bool cache = HandlesCacheOn();
		if (cache) {
			const uint64_t gen = m_handles_gen.load(std::memory_order_acquire);
			std::lock_guard<std::mutex> last(m_handles_mutex);
			if (m_last_handles_gen == gen) {
				return m_last_handles;
			}
		}
		GemLockSite gem_lock_site(__func__);
		std::unique_lock<TimedMutex> lock(m_lock, std::try_to_lock);
		if (!lock.owns_lock()) {
			// Release m_handles_mutex before waiting for m_lock: the holder of m_lock takes
			// m_handles_mutex below to publish its list, so waiting with both would deadlock.
			{
				std::lock_guard<std::mutex> last(m_handles_mutex);
				if (cache ? m_last_handles_gen != 0 : !m_last_handles.empty()) {
					return m_last_handles;
				}
			}
			lock.lock();
		}
		const uint64_t        cur_gen = m_handles_gen.load(std::memory_order_acquire);
		std::vector<uint32_t> handles;
		handles.reserve(m_blocks.size() + m_external.size() + m_carves.size() + 1);
		for (const auto& block: m_blocks) {
			if (block.resident && !block.bo.always_valid) {
				handles.push_back(block.bo.handle);
			}
		}
		if (!m_dummy.always_valid) {
			handles.push_back(m_dummy.handle);
		}
		for (const auto& [start, carve]: m_carves) {
			handles.push_back(carve.bo.handle);
		}
		for (const auto& [vaddr, ext]: m_external) {
			if (ext.handle != 0) {
				handles.push_back(ext.handle);
			}
		}
		{
			std::lock_guard<std::mutex> last(m_handles_mutex);
			m_last_handles     = handles;
			m_last_handles_gen = cur_gen;
		}
		return handles;
	}

	// Looks up the GEM buffer backing `offset` and where `offset` lies in it: the carve holding it
	// (CarveGuestRange), else its block's buffer. Returns false if `offset` is out of range or its
	// block is not resident.
	bool Lookup(uint64_t offset, uint32_t* handle, uint64_t* offset_in_block) const {
		if (offset >= m_size) {
			return false;
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		if (const auto c = FindCarveUnlocked(offset); c != m_carves.end()) {
			if (handle != nullptr) {
				*handle = c->second.bo.handle;
			}
			if (offset_in_block != nullptr) {
				*offset_in_block = offset - c->first;
			}
			return true;
		}
		const uint64_t index = offset / BlockSize();
		if (!m_blocks[index].resident) {
			return false;
		}
		if (handle != nullptr) {
			*handle = m_blocks[index].bo.handle;
		}
		if (offset_in_block != nullptr) {
			*offset_in_block = offset - index * BlockSize();
		}
		return true;
	}

	// Display buffers as scan-out buffers (KYTY_DIRECT_PRESENT, see nativeShadow.h). On the PS5 a display
	// buffer is ordinary GPU memory that the display engine reads where the title rendered it, so a flip
	// moves no pixels. Here the display is gamescope and, through it, a DCN plane, which take a client
	// buffer for scan-out only as one dma-buf in contiguous VRAM: without amdgpu.sg_display, which stays as
	// the system has it, the display pins scan-out buffers in VRAM, and the GTT blocks are neither one
	// buffer nor VRAM. So at registration the backing of a display buffer moves into a VRAM buffer of its
	// own, a carve, mapped at the same guest addresses for the CPU and the GPU.
	struct CarveInfo {
		int      dmabuf_fd = -1; // owned by GemBacking, valid while the backing lives; consumers dup() it
		uint32_t handle    = 0;  // in DrmFd()
		uint64_t bo_size   = 0;
		uint64_t bo_offset = 0;  // where `vaddr` starts in the buffer (0 for an exact carve)
	};

	// Moves the backing behind guest [vaddr, vaddr + size) into one VRAM scan-out buffer: every CPU
	// mapping of those backing bytes (all views, the alias slot) and every GPU mapping (views mapped for
	// the GPU) follows, at the same addresses. The block buffers under it stay as they are, so nothing is
	// freed and nothing waits for the GPU. A range already inside a carve returns that carve (bo_offset
	// is the range's offset inside it) and marks it registered again. Carves of buffers no longer
	// registered that lie wholly inside the range are replaced: their data is copied into the new carve
	// and their buffers retired (a title that registers larger display buffers over the memory of
	// smaller ones it unregistered: Demon's Souls, 1080p at start, then 4K at the same addresses).
	// False, and nothing changed, when the range is not one contiguous range of the backing, a view of
	// it is executable, it overlaps a registered carve or one that reaches past it, the budget refuses (KYTY_DIRECT_PRESENT_VRAM_MIB, default 160: the carves
	// together, no more) or a step before the move fails. Blocks for the copy (a few ms for 32 MiB) and
	// for the page-table updates (VaSync, at most 50 ms); takes m_lock.
	// GPU writes to the range between the copy and the GPU remap still go to the old block buffer and
	// are lost: registration comes before a buffer is first rendered, as on the PS5, and the old buffer
	// stays valid, so nothing faults.
	// `gtt` (KYTY_PRESENT_IMPORT_GTT, the presenter's import carves only): the carve is a GTT buffer instead,
	// for consumers that need one buffer but not scan-out; it takes system RAM rather than the VRAM carve-out
	// (the block buffers under it stay, so the range is held twice). Budgeted apart from the VRAM carves, with
	// the same cap. A VRAM carve is wanted over an existing GTT one: false (a GTT carve cannot scan out).
	bool CarveGuestRange(uint64_t vaddr, uint64_t size, CarveInfo* out, bool gtt = false) {
		VaJournal::Scope va_journal_scope(VaJournal::tCarve);
		if (size == 0 || out == nullptr) {
			return false;
		}
		if (((vaddr | size) & (kCarvePage - 1)) != 0) {
			std::fprintf(stderr, "GemBacking: display buffer 0x%llx (+0x%llx) not carved: not page aligned\n",
			             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size));
			return false;
		}
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		VaSync                      va_sync(*this);
		uint64_t                    b = 0;
		if (!ResolveContiguousUnlocked(vaddr, size, &b)) {
			std::fprintf(stderr, "GemBacking: display buffer 0x%llx (+0x%llx) not carved: not one contiguous range of direct memory\n",
			             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size));
			return false;
		}
		if (const auto c = FindCarveUnlocked(b); c != m_carves.end() && b + size <= c->first + c->second.size) {
			if (c->second.gtt && !gtt) {
				std::fprintf(stderr, "GemBacking: display buffer 0x%llx (+0x%llx) not carved into VRAM: it is carved in GTT for the "
				                     "presenter's import (KYTY_PRESENT_IMPORT_GTT)\n",
				             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size));
				return false;
			}
			c->second.registered = true;
			*out                 = CarveInfo {c->second.bo.dmabuf_fd, c->second.bo.handle, c->second.size, b - c->first};
			return true;
		}
		WinSettleBackingUnlocked(b, size);
		std::vector<uint64_t> replaced; // backing starts of the carves this one replaces
		uint64_t              replaced_bytes = 0;
		bool                  replaceable    = true;
		if (CarveOverlapsUnlocked(b, size)) {
			for (const auto& [at, carve]: m_carves) {
				if (at < b + size && at + carve.size > b) {
					if (carve.registered || at < b || at + carve.size > b + size) {
						replaceable = false;
					} else {
						replaced.push_back(at);
						replaced_bytes += carve.gtt == gtt ? carve.size : 0;
					}
				}
			}
		}
		if (!replaceable) {
			std::fprintf(stderr, "GemBacking: display buffer 0x%llx (+0x%llx) not carved: it overlaps another display buffer's carve in part "
			             "(backing 0x%llx +0x%llx)\n", static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size),
			             static_cast<unsigned long long>(b), static_cast<unsigned long long>(size));
			for (const auto& [at, carve]: m_carves) {
				if (at < b + size && at + carve.size > b) {
					std::fprintf(stderr, "GemBacking:   it meets carve backing 0x%llx +0x%llx\n", static_cast<unsigned long long>(at),
					             static_cast<unsigned long long>(carve.size));
				}
			}
			return false;
		}
		// The data is copied from the block buffers, so every block under the range must be one. With
		// residency at allocation (the default) they all are already.
		for (uint64_t index = b / BlockSize(); index <= (b + size - 1) / BlockSize(); index++) {
			if (m_blocks[index].code || (!m_blocks[index].resident && !PromoteBlockUnlocked(index))) {
				std::fprintf(stderr, "GemBacking: display buffer 0x%llx (+0x%llx) not carved: block %llu %s\n",
				             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size),
				             static_cast<unsigned long long>(index), m_blocks[index].code ? "holds executable views" : "could not be made resident");
				return false;
			}
		}
		const uint64_t carved_here = gtt ? m_carved_gtt_bytes : m_carved_bytes;
		if (carved_here - replaced_bytes + size > CarveBudget()) {
			std::fprintf(stderr, "GemBacking: display buffer 0x%llx (+%llu MiB) not carved: %llu MiB carved in %s already, budget %llu MiB "
			                     "(KYTY_DIRECT_PRESENT_VRAM_MIB)\n",
			             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size >> 20u),
			             static_cast<unsigned long long>(carved_here >> 20u), gtt ? "GTT" : "VRAM",
			             static_cast<unsigned long long>(CarveBudget() >> 20u));
			return false;
		}
		Bo bo;
		if (!(gtt ? CreateCarveGttBo(size, &bo) : CreateScanoutBo(size, &bo))) {
			return false;
		}
		// Sources: the block buffers, each mapped whole (cached GTT). Destination: the carve through its
		// dma-buf (VRAM through the BAR, write-combined). Kept in a heap job, see MoveBlock.
		auto job     = std::make_unique<MoveJob>();
		job->size    = size;
		job->bo      = &bo;
		job->bo_size = size;
		job->bo_cpu  = MapBoWhole(bo, size);
		std::vector<std::pair<uint8_t*, uint64_t>> sources; // (mapping, size), unmapped at the end
		// Bytes under a carve being replaced come from that carve: the block buffers under a carve hold the
		// data from before it was made.
		bool ok = job->bo_cpu != nullptr &&
		          ForEachBackingPiece(b, size, [&](const Bo& src, uint64_t src_size, uint64_t inner, bool resident, bool /*carved*/,
		                                           uint64_t done, uint64_t part) {
			          uint8_t* const from = resident ? MapBoWhole(src, src_size) : nullptr;
			          if (from == nullptr) {
				          return false;
			          }
			          sources.emplace_back(from, src_size);
			          job->copies.push_back(CopySrc {from + inner, part, done});
			          return true;
		          });
		// Every CPU mapping of the backing range: the alias slot, then each view piece split at protection
		// boundaries, as PromoteBlockUnlocked does. Offsets are from `b`, the carve's first byte.
		std::vector<std::pair<uint64_t, uint64_t>> gpu_pieces; // (guest address, offset in the carve)
		std::vector<uint64_t>                      gpu_lengths;
		bool                                       executable = false;
		if (ok) {
			job->pieces.push_back(MovePiece {reinterpret_cast<uint64_t>(m_alias + b), size, PROT_READ | PROT_WRITE, 0});
			std::optional<HostMaps> maps;
			for (const auto& [view_addr, view]: ViewsOverlappingUnlocked(b, size)) {
				const uint64_t vs = std::max(view.offset, b);
				const uint64_t ve = std::min(view.offset + view.size, b + size);
				if (vs >= ve) {
					continue;
				}
				const uint64_t guest = view_addr + (vs - view.offset);
				if (!maps) {
					maps.emplace();
				}
				maps->ForEach(guest, ve - vs, [&](uint64_t s, uint64_t len, int prot) {
					job->pieces.push_back(MovePiece {s, len, prot, vs - b + (s - guest)});
					executable = executable || (prot & PROT_EXEC) != 0;
				});
				if (view.gpu) {
					gpu_pieces.emplace_back(guest, vs - b);
					gpu_lengths.push_back(ve - vs);
				}
			}
		}
		if (!ok || executable) {
			// A dma-buf cannot be mapped executable, and a range the guest runs code from is no display buffer.
			std::fprintf(stderr, "GemBacking: display buffer 0x%llx (+0x%llx) not carved: %s\n", static_cast<unsigned long long>(vaddr),
			             static_cast<unsigned long long>(size), executable ? "a view of it is executable" : "a CPU mapping failed");
			for (const auto& [p, n]: sources) {
				::munmap(p, n);
			}
			if (job->bo_cpu != nullptr) {
				::munmap(job->bo_cpu, size);
			}
			CloseBo(bo);
			return false;
		}
		RunOnMover(job.get());
		if (!job->moved) {
			// As for a block promotion: some mappings may already be on the carve and a failed MAP_FIXED may
			// have dropped the old one, so there is nothing consistent to roll back to. The carve is kept.
			std::fprintf(stderr, "GemBacking: remapping display buffer 0x%llx onto its carve failed: %s\n",
			             static_cast<unsigned long long>(vaddr), std::strerror(errno));
		}
		for (const auto& [p, n]: sources) {
			::munmap(p, n);
		}
		::munmap(job->bo_cpu, size);
		// GPU mappings of every view of the range now map the carve. Plain page flags: the coherent MTYPE
		// is for system memory the CPU shares, and the CPU does not share display buffers.
		{
			Va2Batch batch(*this);
			for (size_t i = 0; i < gpu_pieces.size(); i++) {
				VaOp(AMDGPU_VA_OP_REPLACE, bo.handle, gpu_pieces[i].first, gpu_pieces[i].second, gpu_lengths[i]);
			}
		}
		MarkVaStale(); // KFD queues may hold translations to the block buffers: flushed before the next KFD submission
		// Every CPU and GPU mapping of the replaced carves' bytes now maps the new carve (they lie inside it).
		for (const uint64_t at: replaced) {
			auto it = m_carves.find(at);
			std::fprintf(stderr, "GemBacking: display buffer 0x%llx replaces the carve of a display buffer no longer registered "
			                     "(backing 0x%llx +0x%llx, %s BO %u)\n",
			             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(at),
			             static_cast<unsigned long long>(it->second.size), it->second.gtt ? "GTT" : "VRAM", it->second.bo.handle);
			(it->second.gtt ? m_carved_gtt_bytes : m_carved_bytes) -= it->second.size;
			RetireBoUnlocked(it->second.bo);
			m_carves.erase(it);
		}
		m_carves[b] = Carve {bo, size, true, gtt};
		m_dmabuf_gen.fetch_add(1, std::memory_order_release); // KYTY_GEM_DMABUF_CACHE: the bytes now lie in the carve
		m_handles_gen.fetch_add(1, std::memory_order_release);
		m_listed_handles_gen.fetch_add(1, std::memory_order_release);
		(gtt ? m_carved_gtt_bytes : m_carved_bytes) += size;
		uint64_t usable = 0;
		uint64_t used   = 0;
		VramHeapUnlocked(&usable, &used);
		std::fprintf(stderr, "GemBacking: display buffer 0x%llx (+%llu MiB) carved into %s BO %u (VRAM used %llu/%llu MiB, %llu MiB carved "
		                     "in VRAM, %llu MiB in GTT)\n",
		             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size >> 20u), gtt ? "GTT" : "VRAM", bo.handle,
		             static_cast<unsigned long long>(used >> 20u), static_cast<unsigned long long>(usable >> 20u),
		             static_cast<unsigned long long>(m_carved_bytes >> 20u), static_cast<unsigned long long>(m_carved_gtt_bytes >> 20u));
		*out = CarveInfo {bo.dmabuf_fd, bo.handle, size, 0};
		return true;
	}

	// The carve holding [vaddr, vaddr + size) stops (or starts) being a registered display buffer. The
	// carve itself stays: its data lives there for the process lifetime, and registering the same range
	// again reuses it.
	void SetCarveRegistered(uint64_t vaddr, uint64_t size, bool registered) {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		uint64_t                    b = 0;
		if (size == 0 || !ResolveContiguousUnlocked(vaddr, size, &b)) {
			return;
		}
		if (const auto c = FindCarveUnlocked(b); c != m_carves.end() && b + size <= c->first + c->second.size) {
			c->second.registered = registered;
		}
	}

	// True when guest [vaddr, vaddr + size) lies wholly in one carve.
	[[nodiscard]] bool IsCarved(uint64_t vaddr, uint64_t size) const {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		uint64_t                    b = 0;
		if (size == 0 || m_carves.empty() || !ResolveContiguousUnlocked(vaddr, size, &b)) {
			return false;
		}
		const auto c = FindCarveUnlocked(b);
		return c != m_carves.end() && b + size <= c->first + c->second.size;
	}

	// The CPU-visible VRAM heap (AMDGPU_INFO_MEMORY's cpu_accessible_vram): usable and used bytes, for the
	// whole device. False when the query fails. Takes no lock.
	[[nodiscard]] bool VramHeap(uint64_t* usable, uint64_t* used) const { return VramHeapUnlocked(usable, used); }

	[[nodiscard]] uint64_t CarvedBytes() const {
		GemLockSite gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		return m_carved_bytes;
	}

private:
	struct Bo {
		uint32_t handle       = 0;  // in m_drm_fd
		int      dmabuf_fd    = -1; // -1 for an always-valid buffer
		uint64_t kfd_handle   = 0;  // the KFD allocation behind `handle` (KFD memory), 0 otherwise
		uint64_t mmap_offset  = 0;  // an always-valid buffer's DRM mmap offset
		bool     always_valid = false;
	};
	struct Block {
		Bo       bo;
		uint64_t size     = 0;
		bool     resident = false;
		bool     code     = false; // holds executable views: stays in the memfd (see PromoteBlockUnlocked)
	};
	// A display buffer's backing bytes [key, key + size) in a VRAM buffer of their own (CarveGuestRange),
	// from offset 0 of `bo`. Keyed by backing offset, not guest address, so every view of those bytes
	// follows it: guest aliases, a later MapView of the same direct memory and the alias slot. The bytes
	// of the block buffers under it are no longer mapped anywhere. Never undone.
	struct Carve {
		Bo       bo;                 // VRAM (GTT when `gtt`), explicit sync, exported (bo.dmabuf_fd >= 0), not always valid
		uint64_t size       = 0;     // the buffer's size
		bool     registered = false; // a video-out display buffer right now
		bool     gtt        = false; // a GTT carve for the presenter's import (KYTY_PRESENT_IMPORT_GTT), never scanned out
	};
	static constexpr uint64_t kCarvePage = 4096;
	// A guest view: `size` bytes of the backing from `offset`, mapped at the key address; `gpu` when
	// it is also mapped into the GPU VM.
	struct View {
		uint64_t size   = 0;
		uint64_t offset = 0;
		bool     gpu    = false;
	};

	// Adds the view at `vaddr` to (or removes it from) the lists of the blocks its bytes lie in (m_block_views).
	void IndexViewUnlocked(uint64_t vaddr, const View& view, bool add) {
		if (view.size == 0) {
			return;
		}
		const uint64_t first = view.offset / BlockSize();
		const uint64_t last  = (view.offset + view.size - 1) / BlockSize();
		if (add && m_block_views.size() <= last) {
			m_block_views.resize(last + 1);
		}
		for (uint64_t b = first; b <= last && b < m_block_views.size(); b++) {
			auto& list = m_block_views[b];
			if (add) {
				list.push_back(vaddr);
			} else if (auto it = std::find(list.begin(), list.end(), vaddr); it != list.end()) {
				*it = list.back();
				list.pop_back();
			}
		}
	}
	// Records the view at `vaddr`, replacing one that starts there, and keeps the block index in step.
	void SetViewUnlocked(uint64_t vaddr, const View& view) {
		if (auto it = m_views.find(vaddr); it != m_views.end()) {
			IndexViewUnlocked(vaddr, it->second, false);
			it->second = view;
		} else {
			m_views.emplace(vaddr, view);
		}
		IndexViewUnlocked(vaddr, view, true);
	}
	// The views that may map bytes of backing [offset, offset + size), in guest-VA order (as a walk of m_views gives
	// them; callers still clip each one). KYTY_NATIVE_GPU_VIEW_INDEX (live; 1 by default): the blocks' lists; 0: every view.
	std::vector<std::pair<uint64_t, View>> ViewsOverlappingUnlocked(uint64_t offset, uint64_t size) const {
		static const Common::Live::Int use_index("KYTY_NATIVE_GPU_VIEW_INDEX", 1);
		std::vector<std::pair<uint64_t, View>> out;
		if (size == 0) {
			return out;
		}
		if (use_index.Get() == 0) {
			out.assign(m_views.begin(), m_views.end());
			return out;
		}
		std::vector<uint64_t> addrs;
		const uint64_t        first = offset / BlockSize();
		const uint64_t        last  = (offset + size - 1) / BlockSize();
		for (uint64_t b = first; b <= last && b < m_block_views.size(); b++) {
			addrs.insert(addrs.end(), m_block_views[b].begin(), m_block_views[b].end());
		}
		std::sort(addrs.begin(), addrs.end());
		addrs.erase(std::unique(addrs.begin(), addrs.end()), addrs.end());
		out.reserve(addrs.size());
		for (const uint64_t a: addrs) {
			if (const auto it = m_views.find(a); it != m_views.end()) {
				out.emplace_back(a, it->second);
			}
		}
		// KYTY_NATIVE_GPU_VIEW_INDEX_CHECK=1 (live): compare with a walk of every view; a view the walk finds overlapping
		// the range and the index does not is logged (the index would leave it out of a promotion).
		static const Common::Live::Int check("KYTY_NATIVE_GPU_VIEW_INDEX_CHECK", 0);
		if (check.Get() == 1) {
			size_t missing = 0;
			for (const auto& [va, v]: m_views) {
				if (v.offset < offset + size && offset < v.offset + v.size &&
				    !std::binary_search(addrs.begin(), addrs.end(), va)) {
					missing++;
				}
			}
			static std::atomic<uint64_t> checks {0}, bad {0};
			const uint64_t               n = checks.fetch_add(1, std::memory_order_relaxed) + 1;
			if (missing != 0) {
				bad.fetch_add(1, std::memory_order_relaxed);
				std::fprintf(stderr, "GemBacking: view index misses %zu view(s) of backing 0x%llx +0x%llx\n", missing,
				             static_cast<unsigned long long>(offset), static_cast<unsigned long long>(size));
			}
			if (missing != 0 || n % 200 == 1) {
				char line[160];
				std::snprintf(line, sizeof(line), "[view-index] checks=%llu mismatches=%llu views=%zu", static_cast<unsigned long long>(n),
				              static_cast<unsigned long long>(bad.load()), m_views.size());
				Common::Live::Stat(line);
			}
		}
		return out;
	}


	GemBacking() = default;
	friend struct GemBackingMappingTest;

	int Ioctl(unsigned long request, void* arg) const {
		int r = -1;
		do {
			r = ::ioctl(m_drm_fd, request, arg);
		} while (r == -1 && (errno == EINTR || errno == EAGAIN));
		return r == -1 ? -errno : 0;
	}

	// KYTY_NATIVE_GPU_MTYPE=uc|nc|cc|wc (experiment): the GL2 cache mode of guest memory's GPU
	// mappings instead of amdgpu's default for GTT. uc makes every GPU write reach memory at once, so
	// the CPU sees a label without a cache write-back.
	static uint32_t MtypeFlags() {
		static const uint32_t flags = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_MTYPE");
			if (v == nullptr) {
				return 0u;
			}
			const std::string m = v;
			return m == "uc" ? AMDGPU_VM_MTYPE_UC : m == "nc" ? AMDGPU_VM_MTYPE_NC : m == "cc" ? AMDGPU_VM_MTYPE_CC
			                                     : m == "wc"  ? AMDGPU_VM_MTYPE_WC
			                                                  : 0u;
		}();
		return flags;
	}
	static inline const uint32_t kRwxPageFlags =
	    AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_PAGE_EXECUTABLE | MtypeFlags();

	// KYTY_NATIVE_GPU_GARLIC=1 (experiment): a block that lies wholly in GPU-only direct memory (types from
	// KYTY_NATIVE_GPU_GARLIC_TYPES, default 11, SCE_KERNEL_MTYPE_C) gets a write-combined buffer (CPU_GTT_USWC): the
	// GPU then reaches it without snooping the CPU caches, the way the PS5 GPU reaches its Garlic memory, and the CPU
	// writes it through write-combining as a PS5 title expects of that type. KYTY_NATIVE_GPU_BO_USWC=1 did that for
	// every block, which made the CPU's reads of shared memory crawl; here memory the CPU reads stays cached.
	static bool GarlicWanted() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_GARLIC");
			return v != nullptr && v[0] == '1';
		}();
		return on;
	}
	static const std::vector<int>& GarlicTypes() {
		static const std::vector<int> types = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_GARLIC_TYPES");
			if (v == nullptr || v[0] == '\0') {
				return std::vector<int> {11};
			}
			std::vector<int> t;
			for (const char* p = v; *p != '\0';) {
				char*      next = nullptr;
				const long n    = std::strtol(p, &next, 0);
				if (next == p) {
					break;
				}
				t.push_back(static_cast<int>(n));
				p = *next == ',' ? next + 1 : next;
			}
			return t;
		}();
		return types;
	}
	// Ranges start -> end: [s, e) in or out of `m`.
	static void SetRange(std::map<uint64_t, uint64_t>& m, uint64_t s, uint64_t e, bool in) {
		auto it = m.lower_bound(s);
		if (it != m.begin() && std::prev(it)->second > s) {
			it = std::prev(it);
		}
		while (it != m.end() && it->first < e) {
			const auto [a, b] = *it;
			it                = m.erase(it);
			if (a < s) {
				m.emplace(a, s);
			}
			if (b > e) {
				m.emplace(e, b);
			}
		}
		if (in) {
			// merge with neighbours that touch
			uint64_t ns = s, ne = e;
			auto     next = m.lower_bound(s);
			if (next != m.end() && next->first == e) {
				ne = next->second;
				next = m.erase(next);
			}
			if (next != m.begin() && std::prev(next)->second == s) {
				ns = std::prev(next)->first;
				m.erase(std::prev(next));
			}
			m.emplace(ns, ne);
		}
	}
	// True when [s, e) lies in one range of `m`.
	static bool CoversRange(const std::map<uint64_t, uint64_t>& m, uint64_t s, uint64_t e) {
		auto it = m.upper_bound(s);
		return it != m.begin() && std::prev(it)->second >= e;
	}

	static bool CoherentType(int type) {
		const auto& types = CoherentTypes();
		return std::find(types.begin(), types.end(), type) != types.end();
	}

public:
	// True when some guest memory type maps coherent (CoherentType).
	static bool AnyCoherentType() { return !CoherentTypes().empty(); }

private:
	static const std::vector<int>& CoherentTypes() {
		static const std::vector<int> types = [] {
			std::vector<int> t;
			const char*      v = std::getenv("KYTY_NATIVE_GPU_COHERENT_TYPES");
			if (v == nullptr || v[0] == '\0') {
				return CoherentMtype() == AMDGPU_VM_MTYPE_RW ? std::vector<int> {12} : std::vector<int> {};
			}
			for (const char* p = v; *p != '\0';) {
				char*      next = nullptr;
				const long n    = std::strtol(p, &next, 0);
				if (next == p) {
					break; // "none" and anything else that is not a number
				}
				t.push_back(static_cast<int>(n));
				p = *next == ',' ? next + 1 : next;
			}
			return t;
		}();
		return types;
	}

	// The MTYPE of coherent memory types: C_RW_S (AMDGPU_VM_MTYPE_RW) as the PS5 maps its shared type,
	// where the patched amdgpu has it (tools/bc250-amdgpu, bc250_mtype_rw), else CC.
	static uint32_t CoherentMtype() {
		static const uint32_t mtype = [] {
			FILE* f = std::fopen("/sys/module/amdgpu/parameters/bc250_mtype_rw", "re");
			int   v = 0;
			if (f != nullptr) {
				if (std::fscanf(f, "%d", &v) != 1) {
					v = 0;
				}
				std::fclose(f);
			}
			return v == 1 ? AMDGPU_VM_MTYPE_RW : AMDGPU_VM_MTYPE_CC;
		}();
		return mtype;
	}

	// REPLACE of [vaddr, vaddr + size), backing bytes from `backing` on: the parts in coherent memory
	// with MTYPE CC (unless KYTY_NATIVE_GPU_MTYPE sets one for all). The caller holds m_lock.
	int VaReplace(uint32_t handle, uint64_t vaddr, uint64_t offset_in_bo, uint64_t backing, uint64_t size,
	              bool prepare_bind = false) const {
		if (m_coherent.empty() || MtypeFlags() != 0) {
			return ReplaceBufferPieceUnlocked(handle, vaddr, offset_in_bo, size, kRwxPageFlags, prepare_bind);
		}
		int result = 0;
		uint64_t done = 0;
		while (done < size) {
			const uint64_t at       = backing + done;
			uint64_t       end      = backing + size;
			bool           coherent = false;
			auto           next     = m_coherent.upper_bound(at);
			if (next != m_coherent.begin() && std::prev(next)->second > at) {
				coherent = true;
				end      = std::min(end, std::prev(next)->second);
			} else if (next != m_coherent.end()) {
				end = std::min(end, next->first);
			}
			const uint64_t len = end - at;
			const int one = ReplaceBufferPieceUnlocked(handle, vaddr + done, offset_in_bo + done, len,
			                                           coherent ? kRwxPageFlags | CoherentMtype() : kRwxPageFlags, prepare_bind);
			if (one != 0 && result == 0) {
				if (prepare_bind) {
					return one;
				}
				result = one;
			}
			done += len;
		}
		return result;
	}

	// GEM_VA's page-table update runs on the SDMA after the ioctl returns. A CS job waits for it, a KFD queue does not:
	// GT7 mapped new blocks while loading a race and its compute waves read them before their entries were written
	// (SQC and TCP faults in VMID 8, the gfx ring hung behind them). Each VaOp puts its update's fence on a timeline
	// syncobj, and a mapping call returns once the last one signaled (VaSync), as the PS5 writes the GPU page tables
	// at map time. Bounded at 50 ms: an update may wait for GPU work, which may wait for the caller.
	void InitVaTimeline() {
		VaJournal::Scope va_journal_scope(VaJournal::tInit);
		struct drm_syncobj_create c {};
		if (Ioctl(DRM_IOCTL_SYNCOBJ_CREATE, &c) != 0) {
			return;
		}
		m_va_syncobj = c.handle;
		// A CLEAR of a range nothing maps is a no-op that still installs a fence where the kernel takes the timeline.
		if (VaOp(AMDGPU_VA_OP_CLEAR, 0, kVaProbeAddress, 0, 0x1000)!=0 || !WaitVaUpdates(200)) {
			std::fprintf(stderr, "GemBacking: no GEM_VA update fences from this kernel; mappings return before their page "
			                     "table updates\n");
			struct drm_syncobj_destroy d {};
			d.handle = m_va_syncobj;
			Ioctl(DRM_IOCTL_SYNCOBJ_DESTROY, &d);
			m_va_syncobj = 0;
		}
		InitVaExplicit();
	}

	// GEM_VA2 (b2636d85; KYTY_NATIVE_GPU_VA2=0 turns it off) on a 7.3 kernel with amdgpu 3.66 or later, where Valve's
	// SteamOS kernel has it at 0x1B: probed with a PRT REPLACE on InitVaTimeline's address, which GEM_VA then clears.
	// Only asked by InitVaExplicit when GEM_VA takes no AMDGPU_VM_EXPLICIT_SYNC: a kernel with the flag (the
	// linux-cachyos-bc250 ones, mainline) never sees 0x1B, which is another ioctl elsewhere (AMDGPU_UALINK_HANDLE from
	// 7.4 on). Same conditions as explicit sync, which GEM_VA2 always does.
	void InitVa2() {
		const char* off  = std::getenv("KYTY_NATIVE_GPU_VA2");
		const char* expl = std::getenv("KYTY_NATIVE_GPU_VA_EXPLICIT");
		if ((off != nullptr && off[0] == '0') || (expl != nullptr && expl[0] == '0') || !AlwaysValidWanted()) {
			return;
		}
		struct utsname u {};
		struct drm_version ver {};
		if (::uname(&u) != 0 || std::strncmp(u.release, "7.3.", 4) != 0 || Ioctl(DRM_IOCTL_VERSION, &ver) != 0 ||
		    ver.version_major != 3 || ver.version_minor < 66) {
			return;
		}
		GemVaMapping m {0, AMDGPU_VA_OP_REPLACE, AMDGPU_VM_PAGE_PRT, 0, kVaProbeAddress, 0, 0x1000};
		GemVa2       a;
		std::memset(&a, 0, sizeof(a));
		a.num_mappings = 1;
		a.mappings     = reinterpret_cast<uintptr_t>(&m);
		const int r    = Ioctl(kIoctlGemVa2, &a);
		VaOp(AMDGPU_VA_OP_CLEAR, 0, kVaProbeAddress, 0, 0x1000);
		if (r != 0) {
			std::fprintf(stderr, "GemBacking: amdgpu %d.%d on %s has no usable GEM_VA2 (%s); GEM_VA as before\n",
			             ver.version_major, ver.version_minor, u.release, std::strerror(-r));
			return;
		}
		m_va2 = true;
	}

	// Every GEM_VA carries AMDGPU_VM_EXPLICIT_SYNC (KYTY_NATIVE_GPU_VA_EXPLICIT=0: none), as the PS5 kernel writes page
	// tables without waiting for the GPU. Without it an unmap or a REPLACE (a promotion off the dummy, a view
	// rebound) waits in the kernel for every CS job of this VM (EQ_OWNER), and the one SDMA entity runs page-table
	// updates in order, so every update behind it waits too (50 ms and more under GT7's loads). The kernel honours
	// it for a freed mapping only when its buffer is always valid or the mapping is PRT (amdgpu_vm.c,
	// amdgpu_vm_update_ctx_add_freed_mapping): the blocks and the dummy are, external ranges stay implicit. Unmaps
	// then leave PRT behind (UnbindView). Needs map residency (always-valid blocks); probed with a CLEAR.
	void InitVaExplicit() {
		VaJournal::Scope va_journal_scope(VaJournal::tInit);
		const char* v = std::getenv("KYTY_NATIVE_GPU_VA_EXPLICIT");
		if ((v != nullptr && v[0] == '0') || !AlwaysValidWanted()) {
			return;
		}
		m_va_flag10 = true;
		if (VaOp(AMDGPU_VA_OP_CLEAR, 0, kVaProbeAddress, 0, 0x1000) != 0) {
			m_va_flag10 = false;
			InitVa2(); // Valve's SteamOS 7.3 kernel: no flag on GEM_VA, GEM_VA2 instead
		}
		m_va_explicit = m_va_flag10 || m_va2;
		if (!m_va_explicit) {
			m_va_refused = true;
			std::fprintf(stderr, "GemBacking: this kernel takes no AMDGPU_VM_EXPLICIT_SYNC; page-table updates sync implicitly\n");
			return;
		}
		std::fprintf(stderr, "GemBacking: page-table updates with explicit sync (%s; KYTY_NATIVE_GPU_VA_EXPLICIT=0 turns it off); unmaps leave PRT\n",
		             m_va2 ? "GEM_VA2 for REPLACE and MAP, CLEAR and UNMAP implicit" : "GEM_VA flag");
	}
public:
	// KYTY_NATIVE_GPU_VA_DEFER (on unless =0; not with the VM completion experiments): see VaSync.
	bool VaDeferWanted() const {
		static const bool enabled = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_VA_DEFER");
			const bool  on = v == nullptr || v[0] != '0';
			std::fprintf(stderr, "GemBacking: the title's mapping calls %s for their page-table updates (KYTY_NATIVE_GPU_VA_DEFER=%s)\n",
			             on ? "do not wait; KFD submissions wait" : "wait", on ? "1" : "0");
			return on;
		}();
		return enabled && m_va_syncobj != 0 && !VmCompletionWanted();
	}
	void DeferVaPoint(uint64_t point) const {
		uint64_t cur = m_va_deferred.load(std::memory_order_relaxed);
		while (cur < point && !m_va_deferred.compare_exchange_weak(cur, point, std::memory_order_release, std::memory_order_relaxed)) {
		}
		m_va_deferred_n.fetch_add(1, std::memory_order_relaxed);
		ReportVaStats();
	}
	void NoteVaLanded(uint64_t point) const {
		uint64_t cur = m_va_landed.load(std::memory_order_relaxed);
		while (cur < point && !m_va_landed.compare_exchange_weak(cur, point, std::memory_order_release, std::memory_order_relaxed)) {
		}
	}
	// The latest page-table update a mapping call left for later (DeferVaPoint); 0 before the first.
	[[nodiscard]] uint64_t VaDeferredPoint() const { return m_va_deferred.load(std::memory_order_acquire); }
	// Before a KFD submission: the page-table updates mapping calls left (DeferVaPoint) up to `upto` are in the page
	// tables, so the queue's waves translate what the title mapped before it submitted the buffers in it (the PS5's
	// rule: a mapping is there for GPU work submitted after the call returned; `upto` is the latest deferred point when
	// those buffers were submitted). Most have landed long before. False on a timeout (50 ms: the update waits for
	// CS jobs, one of which may wait for this very submission).
	// (superkeka's 6068915c8, AMM waits at events) The timeline point of the latest page-table update the kernel took,
	// without the backing lock; 0 without the timeline.
	[[nodiscard]] uint64_t VaIssuedPoint() const { return m_va_syncobj != 0 ? m_va_point_pub.load(std::memory_order_acquire) : 0; }
	// Whether a wait (or a flush after a mapping change) has seen the updates up to `point` in the page tables.
	[[nodiscard]] bool VaLanded(uint64_t point) const {
		return point == 0 || m_va_syncobj == 0 || point <= m_va_landed.load(std::memory_order_acquire);
	}
	// The updates up to `point` are in the page tables when this returns true: at once when a wait saw them already
	// (VaLanded), else after a query or a wait of up to 50 ms on the timeline. Never takes the backing lock. For the
	// points where the title can see what an AMM map made (KYTY_AMM_WAIT_AT_EVENTS, libAmpr). False on a timeout.
	bool WaitVaLanded(uint64_t point) const {
		if (VaLanded(point)) {
			return true;
		}
		const uint32_t handle    = m_va_syncobj;
		uint64_t       now_point = 0;
		struct drm_syncobj_timeline_array q {};
		q.handles       = reinterpret_cast<uintptr_t>(&handle);
		q.points        = reinterpret_cast<uintptr_t>(&now_point);
		q.count_handles = 1;
		if (Ioctl(DRM_IOCTL_SYNCOBJ_QUERY, &q) == 0 && now_point >= point) {
			NoteVaLanded(now_point);
			return true;
		}
		struct timespec now {};
		clock_gettime(CLOCK_MONOTONIC, &now);
		const int64_t start = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
		struct drm_syncobj_timeline_wait w {};
		w.handles       = reinterpret_cast<uintptr_t>(&handle);
		w.points        = reinterpret_cast<uintptr_t>(&point);
		w.timeout_nsec  = start + 50000000;
		w.count_handles = 1;
		w.flags         = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
		const int r     = Ioctl(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w);
		clock_gettime(CLOCK_MONOTONIC, &now);
		const int64_t ns = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec - start;
		m_va_event_wait_ns.fetch_add(static_cast<uint64_t>(ns > 0 ? ns : 0), std::memory_order_relaxed);
		m_va_event_wait_n.fetch_add(1, std::memory_order_relaxed);
		if (r != 0) {
			if (m_va_event_timeouts.fetch_add(1, std::memory_order_relaxed) < 8) {
				std::fprintf(stderr, "GemBacking: an AMM event's wait for page-table update %llu timed out after %.1f ms (%d)\n",
				             static_cast<unsigned long long>(point), static_cast<double>(ns) / 1e6, r);
			}
			ReportVaStats();
			return false;
		}
		NoteVaLanded(point);
		ReportVaStats();
		return true;
	}
	bool WaitVaDeferred(uint64_t upto = ~0ull) const {
		const uint64_t point = std::min(m_va_deferred.load(std::memory_order_acquire), upto);
		if (point == 0 || m_va_syncobj == 0 || m_va_landed.load(std::memory_order_acquire) >= point) {
			return true;
		}
		const uint32_t handle = m_va_syncobj;
		uint64_t       now_point = 0;
		struct drm_syncobj_timeline_array q {};
		q.handles       = reinterpret_cast<uintptr_t>(&handle);
		q.points        = reinterpret_cast<uintptr_t>(&now_point);
		q.count_handles = 1;
		if (Ioctl(DRM_IOCTL_SYNCOBJ_QUERY, &q) == 0 && now_point >= point) {
			NoteVaLanded(now_point);
			return true;
		}
		struct timespec now {};
		clock_gettime(CLOCK_MONOTONIC, &now);
		const int64_t start = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
		struct drm_syncobj_timeline_wait w {};
		w.handles       = reinterpret_cast<uintptr_t>(&handle);
		w.points        = reinterpret_cast<uintptr_t>(&point);
		w.timeout_nsec  = start + 50000000;
		w.count_handles = 1;
		w.flags         = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
		const int r     = Ioctl(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w);
		clock_gettime(CLOCK_MONOTONIC, &now);
		const int64_t ns = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec - start;
		m_va_kfd_wait_ns.fetch_add(static_cast<uint64_t>(ns), std::memory_order_relaxed);
		m_va_kfd_wait_n.fetch_add(1, std::memory_order_relaxed);
		if (ns > 2000000) {
			m_va_kfd_wait_slow.fetch_add(1, std::memory_order_relaxed);
		}
		if (r != 0) {
			if (m_va_kfd_timeouts.fetch_add(1, std::memory_order_relaxed) < 8) {
				std::fprintf(stderr, "GemBacking: a KFD submission's wait for page-table update %llu timed out after %.1f ms (%d)\n",
				             static_cast<unsigned long long>(point), static_cast<double>(ns) / 1e6, r);
			}
			ReportVaStats();
			return false;
		}
		NoteVaLanded(point);
		ReportVaStats();
		return true;
	}
	// Every 10 s while page tables change: how long the title's threads and KFD submissions waited for them.
	void ReportVaStats() const {
		struct timespec now {};
		clock_gettime(CLOCK_MONOTONIC, &now);
		const int64_t t    = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
		int64_t       last = m_va_stats_ns.load(std::memory_order_relaxed);
		if (last == 0) {
			m_va_stats_ns.compare_exchange_strong(last, t);
			return;
		}
		if (t - last < 10000000000ll || !m_va_stats_ns.compare_exchange_strong(last, t)) {
			return;
		}
		const double   secs     = static_cast<double>(t - last) / 1e9;
		const uint64_t n        = m_va_wait_n.exchange(0), ns = m_va_wait_ns.exchange(0), slow = m_va_wait_slow.exchange(0);
		const uint64_t max_us   = m_va_wait_max_us.exchange(0), deferred = m_va_deferred_n.exchange(0);
		const uint64_t kn       = m_va_kfd_wait_n.exchange(0), kns = m_va_kfd_wait_ns.exchange(0), kslow = m_va_kfd_wait_slow.exchange(0);
		std::fprintf(stderr,
		             "GemBacking: page-table updates in %.1f s: %llu waits in mapping calls (%.1f ms, %llu over 2 ms, max %.1f ms), "
		             "%llu left to KFD submissions, which waited %llu times (%.1f ms, %llu over 2 ms, %llu timeouts so far)\n",
		             secs, static_cast<unsigned long long>(n), static_cast<double>(ns) / 1e6, static_cast<unsigned long long>(slow),
		             static_cast<double>(max_us) / 1e3, static_cast<unsigned long long>(deferred), static_cast<unsigned long long>(kn),
		             static_cast<double>(kns) / 1e6, static_cast<unsigned long long>(kslow),
		             static_cast<unsigned long long>(m_va_kfd_timeouts.load()));
		if (const uint64_t en = m_va_event_wait_n.exchange(0); en != 0) {
			std::fprintf(stderr, "GemBacking: AMM events waited for page-table updates %llu times in %.1f s (%.1f ms, %llu timeouts so far)\n",
			             static_cast<unsigned long long>(en), secs, static_cast<double>(m_va_event_wait_ns.exchange(0)) / 1e6,
			             static_cast<unsigned long long>(m_va_event_timeouts.load()));
		}
		if (PresplitExactWanted()) {
			std::fprintf(stderr, "GemBacking: PRT pre-splits in %.1f s: %llu done, %llu skipped (whole PRT pieces at this replacement); %llu, %llu so far\n",
			             secs, static_cast<unsigned long long>(m_presplit_win_done.exchange(0)),
			             static_cast<unsigned long long>(m_presplit_win_skipped.exchange(0)),
			             static_cast<unsigned long long>(m_net_presplits.load()), static_cast<unsigned long long>(m_net_presplits_skipped.load()));
		}
	}
private:
	// Waits for the page-table update of the last VaOp, or of timeline point `at` when not 0 (DeferVaSync: the highest
	// point its scope's calls left), up to `timeout_ms`. False on a timeout or an error. `at` != 0 is called from
	// outside m_lock (a DeferVaSync scope's end): the call counter and the recent ops, which only m_lock guards, are
	// left alone.
	bool WaitVaUpdates(int timeout_ms = 50, uint64_t at = 0) const {
		if (m_va_syncobj == 0) {
			return true;
		}
		const uint32_t handle = m_va_syncobj;
		const uint64_t point  = at != 0 ? at : m_va_point;
		const bool     locked = at == 0;
		struct timespec now {};
		clock_gettime(CLOCK_MONOTONIC, &now);
		const int64_t start = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
		struct drm_syncobj_timeline_wait w {};
		w.handles       = reinterpret_cast<uintptr_t>(&handle);
		w.points        = reinterpret_cast<uintptr_t>(&point);
		w.timeout_nsec  = start + static_cast<int64_t>(timeout_ms) * 1000000;
		w.count_handles = 1;
		w.flags         = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
		const int r     = Ioctl(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w);
		clock_gettime(CLOCK_MONOTONIC, &now);
		const double ms = static_cast<double>(static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec - start) / 1e6;
		if (locked) {
			m_va_waits++;
		}
		{
			const auto us = static_cast<uint64_t>(ms * 1e3);
			m_va_wait_ns.fetch_add(us * 1000u, std::memory_order_relaxed);
			m_va_wait_n.fetch_add(1, std::memory_order_relaxed);
			if (ms > 2.0) {
				m_va_wait_slow.fetch_add(1, std::memory_order_relaxed);
			}
			uint64_t cur = m_va_wait_max_us.load(std::memory_order_relaxed);
			while (cur < us && !m_va_wait_max_us.compare_exchange_weak(cur, us, std::memory_order_relaxed)) {
			}
			if (r == 0) {
				NoteVaLanded(point);
			}
			ReportVaStats();
		}
		if (r == 0) {
			VaJournal::Landed(point, static_cast<uint64_t>(ms * 1e6));
		} else {
			VaJournal::WaitFail(point, r, static_cast<uint64_t>(ms * 1e6));
		}
		if (locked && (r != 0 || ms > 2.0)) {
			if (m_va_slow++ < 24) {
				std::string ops;
				for (uint64_t k = point >= 6 ? point - 5 : 1; k <= point; k++) {
					const auto& e = m_va_recent[k % m_va_recent.size()];
					if (e.point == k) {
						char one[64];
						std::snprintf(one, sizeof(one), " %llu:%s%s/%lluK", static_cast<unsigned long long>(k),
						              e.op == AMDGPU_VA_OP_REPLACE ? "R" : e.op == AMDGPU_VA_OP_CLEAR ? "C" : e.op == AMDGPU_VA_OP_MAP ? "M" : "U",
						              e.target == 2 ? "dummy" : e.target == 1 ? "bo" : "", static_cast<unsigned long long>(e.size >> 10u));
						ops += one;
					}
				}
				std::fprintf(stderr, "GemBacking: page table update of GEM_VA %llu %s after %.1f ms (%llu waits so far); ops%s\n",
				             static_cast<unsigned long long>(point), r != 0 ? "NOT signaled" : "signaled", ms,
				             static_cast<unsigned long long>(m_va_waits), ops.c_str());
			}
		}
        if (r==0) ObserveVaCompletion(point);
        else if(VmCompletionWanted()) {
            if(m_vm_completion.Delay(point)) MarkVaStale();
            std::fprintf(stderr,"VM_COMPLETION deferred=%llu\n",(unsigned long long)point);
        }
        return r == 0;
    }
    // In a mapping call, after its lock: on leaving, waits for the page-table updates its VaOps started (and every
	// one before them, which run in order): views, promotions (the dummy's garbage read as descriptors sent GT7's
	// waves to random addresses), external ranges, an aperture change. Not a view inside a PRT aperture, whose holes
	// read zeros until the update lands (Demon's Souls maps sparse textures there constantly: 2 ms a frame waiting),
	// and not unmapping. The PRT net does not widen that exception: a view the title maps must be in the page tables
	// when the call returns, as on the PS5, whether zeros or nothing were there before.
	// `defer` (KYTY_NATIVE_GPU_VA_DEFER, the title's own mapping calls): the call returns without the wait, and the
	// next KFD submission waits for the update instead (WaitVaDeferred). The kernel runs this VM's CS jobs only after
	// its page-table updates (amdgpu_cs_vm_handling syncs to vm->last_update and the PRT mapping), so gfx and kernel
	// compute rings see the mapping as the PS5's do; KFD user queues bypass that ordering, hence their wait. Without
	// AMDGPU_VM_EXPLICIT_SYNC an update itself waits for every CS job of the VM, so the call waited for the GPU's
	// frame (2-27 ms, hundreds of times a second while the open-world title streams) on the title's thread, under the backing lock.
	// Inside a DeferVaSync scope (KYTY_AMM_VA_BATCH=1, from #61; off by default) the calls only note their last point and whether all of them
	// may defer; the scope's end settles them once (SettleVa), after the backing lock: one wait, or one flush after
	// mapping changes, for a whole batch of AMM mappings. An explicit Finish() mid-call, before more work under the lock
	// (publishing a range as ready), still settles at once.
	struct DeferredVaState {
		const GemBacking* gem       = nullptr;
		uint64_t          point     = 0;
		uint32_t          depth     = 0;
		bool              defer_all = true;
		bool              stale     = false; // KYTY_GEM_PENDING_INDEX: a joined bind made a translation stale
	};
	static DeferredVaState& DeferredVa() {
		thread_local DeferredVaState state {};
		return state;
	}
	// The end of a mapping call (or of a DeferVaSync scope): its page-table updates up to `point` land before what needs
	// them. `defer`: the title's own calls (KYTY_NATIVE_GPU_VA_DEFER). `locked`: called under m_lock (a scope's end is not).
	void SettleVa(uint64_t point, bool defer, bool locked) const {
		const bool later = defer && VaDeferWanted();
		if (later) {
			DeferVaPoint(point);
		}
		// The flush after a mapping change waits for the updates in the kernel: no wait of our own after it.
		const bool flushed = KfdFlushOnMap() && AfterMap(point, later ? 8u : 50u);
		if (!later && !flushed) {
			WaitVaUpdates(50, locked ? 0 : point);
		}
	}
	struct VaSync {
		const GemBacking& g;
		const uint64_t    start;
		bool              on;
		bool              defer = false;
		explicit VaSync(const GemBacking& b, bool wait = true): g(b), start(b.m_va_point), on(wait) {}
		~VaSync() { Finish(true); }
		// KYTY_AMM_WINMAP: the call's queued window GPU ops go to the kernel now, or to the WinScope's end.
		void FlushWin() {
			if (on && g.Win() != nullptr && g.WinGpuQueuedUnlocked()) {
				if (WinBatchHere()) {
					auto& t     = WinThread();
					t.need      = true;
					t.defer_all = t.defer_all && defer;
				} else {
					g.WinFlushGpuUnlocked();
				}
			}
		}
		void Finish(bool at_end = false) {
			FlushWin();
			if (on && g.m_va_point != start) {
				const uint64_t point = g.m_va_point;
				auto&          d     = DeferredVa();
				if (at_end && d.depth != 0 && d.gem == &g) {
					d.point     = std::max(d.point, point);
					d.defer_all = d.defer_all && defer;
				} else {
					g.SettleVa(point, defer, true);
				}
			}
			on = false;
		}
		VaSync(const VaSync&)            = delete;
		VaSync& operator=(const VaSync&) = delete;
	};

	// drm_amdgpu_gem_va with the fields kernels from 6.16 on take (the board's 7.2.7 has them): the update's fence goes
	// to `vm_timeline_syncobj_out` at `vm_timeline_point`. An older kernel reads the first 40 bytes only.
	struct GemVaTimeline {
		uint32_t handle;
		uint32_t pad;
		uint32_t operation;
		uint32_t flags;
		uint64_t va_address;
		uint64_t offset_in_bo;
		uint64_t map_size;
		uint64_t vm_timeline_point;
		uint32_t vm_timeline_syncobj_out;
		uint32_t num_syncobj_handles;
		uint64_t input_fence_syncobj_handles;
	};
	static_assert(sizeof(GemVaTimeline) == 64 && sizeof(drm_amdgpu_gem_va) <= sizeof(GemVaTimeline));

	int ReplaceBufferPieceUnlocked(uint32_t handle, uint64_t vaddr, uint64_t offset_in_bo, uint64_t size,
	                              uint32_t page_flags, bool prepare_bind) const {
		if (prepare_bind && PresplitExactWanted() && PrtNetOnUnlocked() && PrtNetSplit()) {
			const int r = PreparePrtReplaceUnlocked(vaddr, size);
			if (r != 0) {
				return r;
			}
		}
		return VaOp(AMDGPU_VA_OP_REPLACE, handle, vaddr, offset_in_bo, size, page_flags);
	}

	// Valve's AMDGPU_GEM_VA2 (SteamOS 7.3, amdgpu 3.66): an array of VA ops in one ioctl, whose page-table updates go
	// to the SDMA as one submission with one fence, and unmaps of always-valid buffers and PRT synced explicitly, as
	// AMDGPU_VM_EXPLICIT_SYNC asks of GEM_VA. Valve declares the ioctl with drm_amdgpu_gem_va's size (DRM matches the
	// number only). 0x1B is AMDGPU_UALINK_HANDLE from Linux 7.4 on: InitVa2 only probes a 7.3 kernel.
	struct GemVaMapping {
		uint32_t handle;
		uint32_t operation;
		uint32_t flags;
		uint32_t pad;
		uint64_t va;
		uint64_t offset_in_bo;
		uint64_t map_size;
	};
	struct GemVa2 {
		uint32_t num_mappings;
		uint32_t pad;
		uint64_t mappings;
		uint32_t num_syncobjs_in;
		uint32_t num_syncobjs_out;
		uint64_t syncobjs_in;
		uint64_t timeline_points_in;
		uint64_t syncobjs_out;
		uint64_t timeline_points_out;
	};
	static_assert(sizeof(GemVaMapping) == 40 && sizeof(GemVa2) == 56);
	static constexpr unsigned long kIoctlGemVa2 = DRM_IOW(DRM_COMMAND_BASE + 0x1B, GemVaTimeline);

	// In a mapping call: the REPLACE and MAP VaOps until it ends (or Flush) go out as one GEM_VA2. Without GEM_VA2 each
	// VaOp goes out at once, as before. Declared after the call's VaSync, so it flushes before VaSync waits (and before
	// VaSync lets the lock go). Any other VaOp flushes what is queued first, so the kernel sees the ops in their order.
	struct Va2Batch {
		const GemBacking& g;
		bool              on = true;
		explicit Va2Batch(const GemBacking& b): g(b) { g.m_va_batch_depth++; }
		~Va2Batch() { Flush(); }
		int Flush() {
			if (!on) {
				return 0;
			}
			on = false;
			return --g.m_va_batch_depth == 0 ? g.FlushVaBatch() : 0;
		}
		Va2Batch(const Va2Batch&)            = delete;
		Va2Batch& operator=(const Va2Batch&) = delete;
	};

	// The queued REPLACE and MAP ops as one GEM_VA2, its page-table update fence on the timeline (one point for all).
	int FlushVaBatch() const {
		if (m_va_batch.empty()) {
			return 0;
		}
		GemVa2 a;
		std::memset(&a, 0, sizeof(a));
		a.num_mappings  = static_cast<uint32_t>(m_va_batch.size());
		a.mappings      = reinterpret_cast<uintptr_t>(m_va_batch.data());
		uint32_t handle = m_va_syncobj;
		uint64_t point  = 0;
		if (m_va_syncobj != 0) {
			point                 = ++m_va_next_point;
			a.num_syncobjs_out    = 1;
			a.syncobjs_out        = reinterpret_cast<uintptr_t>(&handle);
			a.timeline_points_out = reinterpret_cast<uintptr_t>(&point);
		}
		m_va2_ops += m_va_batch.size();
		m_va2_calls++;
		const int r = Ioctl(kIoctlGemVa2, &a);
		if ((m_va2_calls & 0xffffu) == 0) {
			std::fprintf(stderr, "GemBacking: GEM_VA2: %llu ops in %llu ioctls so far\n",
			             static_cast<unsigned long long>(m_va2_ops), static_cast<unsigned long long>(m_va2_calls));
		}
		if (r == 0) {
			m_va_issued.fetch_add(m_va_batch.size(), std::memory_order_release); // VaIssued: the updates the kernel took
			uint64_t total = 0;
			for (const auto& m: m_va_batch) {
				total += m.map_size;
				TrackPrtPiecesUnlocked(m.operation, m.handle, m.va, m.map_size, m.flags);
				if (VaJournal::On()) {
					VaJournal::Op(m.operation, r, m.handle, m.flags, m.va, m.map_size, m.offset_in_bo, point, VaChanges(), 0);
				}
			}
			if (point != 0) {
				const auto& last = m_va_batch.back();
				m_va_point       = point;
				m_va_point_pub.store(point, std::memory_order_release); // (VaIssuedPoint: KYTY_AMM_WAIT_AT_EVENTS)
				m_va_recent[point % m_va_recent.size()] = {point, last.operation,
				                                           last.handle == m_dummy.handle ? 2u : last.handle != 0 ? 1u : 0u, total,
				                                           static_cast<uint32_t>(m_va_batch.size())};
			}
		} else {
			std::fprintf(stderr, "GemBacking: GEM_VA2 of %zu ops from 0x%llx (+0x%llx) failed: %s\n", m_va_batch.size(),
			             static_cast<unsigned long long>(m_va_batch.front().va),
			             static_cast<unsigned long long>(m_va_batch.front().map_size), std::strerror(-r));
		}
		m_va_batch.clear();
		return r;
	}

	int VaOp(uint32_t op, uint32_t handle, uint64_t vaddr, uint64_t offset_in_bo, uint64_t size,
	         uint32_t page_flags = kRwxPageFlags) const {
		if (Win() != nullptr && !m_win_gpu_off) {
			const int r = WinVaOpUnlocked(op, handle, vaddr, offset_in_bo, size, page_flags);
			if (r != kWinPass) {
				return r;
			}
		}
		return VaOpDirect(op, handle, vaddr, offset_in_bo, size, page_flags);
	}
	int VaOpDirect(uint32_t op, uint32_t handle, uint64_t vaddr, uint64_t offset_in_bo, uint64_t size,
	               uint32_t page_flags = kRwxPageFlags) const {
		// GEM_VA2 for REPLACE and MAP only: Valve's 7.3.1 hands UNMAP its flags as the address, and its CLEAR has no
		// bo_va for the sync after each op (a NULL dereference). CLEAR and UNMAP stay on GEM_VA.
		if (m_va2 && (op == AMDGPU_VA_OP_REPLACE || op == AMDGPU_VA_OP_MAP)) {
			if (m_va_trace != nullptr) {
				m_va_trace->push_back({op, handle, vaddr, size, page_flags});
			}
			m_va_batch.push_back({handle, op, page_flags, 0, vaddr, offset_in_bo, size});
			return m_va_batch_depth == 0 ? FlushVaBatch() : 0;
		}
		if (!m_va_batch.empty()) {
			FlushVaBatch();
		}
		GemVaTimeline v;
		std::memset(&v, 0, sizeof(v));
		v.handle       = handle;
		v.operation    = op;
		v.flags        = page_flags | (m_va_flag10 ? kVmExplicitSync : 0u);
		v.va_address   = vaddr;
		v.offset_in_bo = offset_in_bo;
		v.map_size     = size;
		// (bc250) Inside a VA batch (KYTY_NATIVE_GPU_VA_BATCH=1, EndVaBatch) the kernel skips this update's TLB flush
		// and owes one, paid by the batch's closing update (or any other update of this VM).
		const bool defer = t_va_defer && m_defer_support.load(std::memory_order_relaxed) >= 0;
		if (defer) {
			v.flags |= kBc250DeferTlbFlush;
		}
		if (m_va_syncobj != 0) {
			v.vm_timeline_syncobj_out = m_va_syncobj;
			v.vm_timeline_point       = ++m_va_next_point;
		}
		if (m_va_trace != nullptr) {
			m_va_trace->push_back({op, handle, vaddr, size, page_flags});
		}
		struct timespec va_t0 {};
		clock_gettime(CLOCK_MONOTONIC, &va_t0);
		const auto va_ioctl = [&] {
			return Ioctl(m_va_syncobj != 0 ? static_cast<unsigned long>(DRM_IOW(DRM_COMMAND_BASE + DRM_AMDGPU_GEM_VA, GemVaTimeline))
			                               : static_cast<unsigned long>(DRM_IOCTL_AMDGPU_GEM_VA),
			             &v);
		};
		int r = va_ioctl();
		if (defer && r == -EINVAL && m_defer_support.load(std::memory_order_relaxed) == 0) {
			// A kernel without AMDGPU_VM_BC250_DEFER_TLB_FLUSH: batches off for good, this update as before.
			m_defer_support.store(-1, std::memory_order_relaxed);
			std::fprintf(stderr, "GemBacking: the kernel has no deferred TLB flush; KYTY_NATIVE_GPU_VA_BATCH is off\n");
			v.flags &= ~kBc250DeferTlbFlush;
			if (m_va_syncobj != 0) {
				v.vm_timeline_point = ++m_va_next_point;
			}
			r = va_ioctl();
		} else if (r == 0) {
			if (defer) {
				if (m_defer_support.exchange(1, std::memory_order_relaxed) == 0) {
					std::fprintf(stderr, "GemBacking: deferred TLB flush on (KYTY_NATIVE_GPU_VA_BATCH=1)\n");
				}
				m_defer_owed = true;
				m_defer_last = {op, handle, page_flags, vaddr, offset_in_bo, size};
				m_defer_ops++;
			} else {
				m_defer_owed = false; // this update flushed what was owed
			}
		}
		if (VaJournal::On()) {
			struct timespec va_t1 {};
			clock_gettime(CLOCK_MONOTONIC, &va_t1);
			const int64_t va_ns = (va_t1.tv_sec - va_t0.tv_sec) * 1000000000ll + (va_t1.tv_nsec - va_t0.tv_nsec);
			VaJournal::Op(op, r, handle, page_flags, vaddr, size, offset_in_bo, r == 0 ? v.vm_timeline_point : 0, VaChanges(),
			              static_cast<uint64_t>(va_ns > 0 ? va_ns : 0));
		}
        if (r == 0) {
            TrackPrtPiecesUnlocked(op, handle, vaddr, size, page_flags);
        }
        if (r == 0) {
            m_va_issued.fetch_add(1, std::memory_order_release); // VaIssued: one more update the kernel took
        }
        if(r==0 && v.vm_timeline_point) {
            m_va_point=v.vm_timeline_point;
            m_va_point_pub.store(m_va_point, std::memory_order_release);
            m_va_recent[m_va_point % m_va_recent.size()] = {m_va_point, op, handle == m_dummy.handle ? 2u : handle != 0 ? 1u : 0u, size, 1};
        }
        if (r != 0) {
            std::fprintf(stderr, "GemBacking: GEM_VA op %u at 0x%llx (+0x%llx) failed: %s\n", op,
			             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size),
			             std::strerror(-r));
		}
		return r;
	}

	void GemClose(uint32_t handle) const {
		struct drm_gem_close c;
		std::memset(&c, 0, sizeof(c));
		c.handle = handle;
		NoteAlwaysValidHandle(handle, false);
		VaJournal::Close(handle);
		Ioctl(DRM_IOCTL_GEM_CLOSE, &c);
	}

	// KYTY_NATIVE_GPU_KFD_MEMORY=1: the KFD process of this VM (AMDKFD_IOC_ACQUIRE_VM on m_drm_fd), for
	// KFD buffers. KFD keeps its buffers resident without being listed, which is what lets a KFD
	// user-mode queue (no CS ioctl) reach guest memory; a render-node CS still lists them (an eviction
	// does not wait for a job that did not).
	void InitKfd() {
		const char* v = std::getenv("KYTY_NATIVE_GPU_KFD_MEMORY");
		if ((v == nullptr || v[0] != '1') && !KfdQueuesWanted()) {
			return;
		}
		struct stat st {};
		const int   minor = ::fstat(m_drm_fd, &st) == 0 ? static_cast<int>(st.st_rdev & 0xff) : -1;
		for (int n = 0; n < 16 && m_kfd_gpu == 0; n++) {
			char path[128];
			std::snprintf(path, sizeof(path), "/sys/class/kfd/kfd/topology/nodes/%d/properties", n);
			FILE* f = std::fopen(path, "re");
			if (f == nullptr) {
				continue;
			}
			char line[128];
			int  render_minor = -1;
			while (std::fgets(line, sizeof(line), f) != nullptr) {
				std::sscanf(line, "drm_render_minor %d", &render_minor);
			}
			std::fclose(f);
			if (render_minor >= 128 && (render_minor & 0xff) == (minor & 0xff)) {
				std::snprintf(path, sizeof(path), "/sys/class/kfd/kfd/topology/nodes/%d/gpu_id", n);
				if (FILE* g = std::fopen(path, "re"); g != nullptr) {
					unsigned id = 0;
					if (std::fscanf(g, "%u", &id) == 1) {
						m_kfd_gpu = id;
					}
					std::fclose(g);
				}
			}
		}
		m_kfd_fd = ::open("/dev/kfd", O_RDWR | O_CLOEXEC);
		struct kfd_ioctl_acquire_vm_args acq {};
		acq.drm_fd = static_cast<uint32_t>(m_drm_fd);
		acq.gpu_id = m_kfd_gpu;
		if (m_kfd_fd < 0 || m_kfd_gpu == 0 || ::ioctl(m_kfd_fd, AMDKFD_IOC_ACQUIRE_VM, &acq) != 0) {
			std::fprintf(stderr, "GemBacking: KFD memory unavailable (gpu id %u): %s; using render-node buffers\n", m_kfd_gpu,
			             std::strerror(errno));
			if (m_kfd_fd >= 0) {
				::close(m_kfd_fd);
			}
			m_kfd_fd  = -1;
			m_kfd_gpu = 0;
			return;
		}
		// libhsakmt's first call on a GPU: the process's memory policy, from which KFD programs its VMID's
		// SH_MEM_CONFIG and apertures. Without it the KFD VMID ran with SH_MEM_BASES and SH_MEM_CONFIG 0.
		// kfd_ioctl_set_memory_policy_args with its last field by the name newer headers give it: older ones (the
		// AppImage's build host) call it `pad`. Same layout; the kernel reads misc_process_flag there.
		struct SetMemoryPolicyArgs {
			uint64_t alternate_aperture_base;
			uint64_t alternate_aperture_size;
			uint32_t gpu_id;
			uint32_t default_policy;
			uint32_t alternate_policy;
			uint32_t misc_process_flag;
		};
		static_assert(sizeof(SetMemoryPolicyArgs) == sizeof(kfd_ioctl_set_memory_policy_args));
		static_assert(offsetof(SetMemoryPolicyArgs, alternate_policy) == offsetof(kfd_ioctl_set_memory_policy_args, alternate_policy));
		SetMemoryPolicyArgs policy {};
		policy.gpu_id           = m_kfd_gpu;
		policy.default_policy   = KFD_IOC_CACHE_POLICY_COHERENT;
		policy.alternate_policy = KFD_IOC_CACHE_POLICY_COHERENT;
		policy.misc_process_flag = KfdAlignDwordWanted() ? kKfdProcFlagAlignDword : 0u;
		if (::ioctl(m_kfd_fd, AMDKFD_IOC_SET_MEMORY_POLICY, &policy) != 0) {
			std::fprintf(stderr, "GemBacking: KFD SET_MEMORY_POLICY failed: %s\n", std::strerror(errno));
		} else if (policy.misc_process_flag != 0) {
			KfdAlignDwordByKernel().store(true, std::memory_order_release);
			std::fprintf(stderr, "GemBacking: KFD VMID alignment mode DWORD, kept by the kernel (bc250_kfd_align_dword)\n");
		}
		struct kfd_process_device_apertures ap[4] {};
		struct kfd_ioctl_get_process_apertures_new_args apn {};
		apn.kfd_process_device_apertures_ptr = reinterpret_cast<uintptr_t>(ap);
		apn.num_of_nodes                     = 4;
		if (::ioctl(m_kfd_fd, AMDKFD_IOC_GET_PROCESS_APERTURES_NEW, &apn) == 0) {
			for (uint32_t i = 0; i < apn.num_of_nodes && i < 4; i++) {
				if (ap[i].gpu_id == m_kfd_gpu) {
					std::fprintf(stderr, "GemBacking: KFD apertures: LDS 0x%llx, scratch 0x%llx, GPUVM 0x%llx-0x%llx\n",
					             static_cast<unsigned long long>(ap[i].lds_base), static_cast<unsigned long long>(ap[i].scratch_base),
					             static_cast<unsigned long long>(ap[i].gpuvm_base), static_cast<unsigned long long>(ap[i].gpuvm_limit));
				}
			}
		}
		// KFD queues over always-valid blocks need the KFD process only (queues, the IB buffer).
		m_kfd_memory = (v != nullptr && v[0] == '1') || !AlwaysValidWanted();
		if (!m_kfd_memory) {
			std::fprintf(stderr, "GemBacking: KFD process acquired for queues (gpu id %u); blocks stay always-valid buffers\n", m_kfd_gpu);
			return;
		}
		// KYTY_NATIVE_GPU_KFD_USERPTR=0 keeps the external ranges render-node userptr buffers.
		const char* up = std::getenv("KYTY_NATIVE_GPU_KFD_USERPTR");
		m_kfd_userptr  = KfdQueuesWanted() && (up == nullptr || up[0] != '0');
		std::fprintf(stderr, "GemBacking: blocks%s are KFD buffers (gpu id %u)\n", m_kfd_userptr ? " and external ranges" : "",
		             m_kfd_gpu);
	}

	int KfdIoctl(unsigned long request, void* arg) const {
		int r = -1;
		do {
			r = ::ioctl(m_kfd_fd, request, arg);
		} while (r == -1 && (errno == EINTR || errno == EAGAIN));
		return r == -1 ? -errno : 0;
	}

	// A KFD GTT buffer at a private VA of its own (KFD maps every allocation somewhere), exported as a
	// dma-buf and imported into m_drm_fd, so it is used exactly like a render-node buffer.
	bool CreateKfdBo(uint64_t size, Bo* out, uint32_t extra_flags = 0, uint64_t* va = nullptr) const {
		struct kfd_ioctl_alloc_memory_of_gpu_args a {};
		a.va_addr = m_kfd_va_next;
		a.size    = size;
		a.gpu_id  = m_kfd_gpu;
		a.flags   = KFD_IOC_ALLOC_MEM_FLAGS_GTT | KFD_IOC_ALLOC_MEM_FLAGS_WRITABLE | KFD_IOC_ALLOC_MEM_FLAGS_EXECUTABLE |
		          KFD_IOC_ALLOC_MEM_FLAGS_NO_SUBSTITUTE | extra_flags;
		int r = KfdIoctl(AMDKFD_IOC_ALLOC_MEMORY_OF_GPU, &a);
		if (r != 0) {
			std::fprintf(stderr, "GemBacking: KFD allocation of %llu MiB failed: %s\n",
			             static_cast<unsigned long long>(size >> 20), std::strerror(-r));
			return false;
		}
		if (va != nullptr) {
			*va = a.va_addr;
		}
		m_kfd_va_next += (size + (2ull << 20) - 1) & ~((2ull << 20) - 1);
		Bo bo;
		bo.kfd_handle = a.handle;
		struct kfd_ioctl_map_memory_to_gpu_args mp {};
		mp.handle               = a.handle;
		mp.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&m_kfd_gpu);
		mp.n_devices            = 1;
		struct kfd_ioctl_export_dmabuf_args ex {};
		ex.handle = a.handle;
		ex.flags  = O_RDWR | O_CLOEXEC;
		struct drm_prime_handle ph {};
		if ((r = KfdIoctl(AMDKFD_IOC_MAP_MEMORY_TO_GPU, &mp)) != 0 || (r = KfdIoctl(AMDKFD_IOC_EXPORT_DMABUF, &ex)) != 0) {
			std::fprintf(stderr, "GemBacking: KFD map/export failed: %s\n", std::strerror(-r));
			CloseBo(bo);
			return false;
		}
		bo.dmabuf_fd = static_cast<int>(ex.dmabuf_fd);
		ph.fd        = bo.dmabuf_fd;
		if ((r = Ioctl(DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph)) != 0) {
			std::fprintf(stderr, "GemBacking: KFD buffer import failed: %s\n", std::strerror(-r));
			CloseBo(bo);
			return false;
		}
		bo.handle = ph.handle;
		VaJournal::NoteHandle(bo.handle, VaJournal::cKfd);
		*out      = bo;
		return true;
	}

	// KYTY_NATIVE_GPU_EXPORT_EXPLICIT_SYNC=1 (exactly "1", read once; unset or anything else: off; the beta fork, whose
	// switch this is, has it on by default): CreateBo's buffers get AMDGPU_GEM_CREATE_EXPLICIT_SYNC, as the VRAM scan-out
	// buffer (CreateScanoutBo) has. Without it every AMDGPU_CS that lists such a buffer leaves its fence on the buffer's
	// dma_resv as an implicit write, and a CS of another owner (the presenter's Vulkan device, which imports the display
	// buffers as dma-bufs) waits for it, and the other way round. With it, the fences are bookkeeping only and nobody
	// waits on them: the presenter is ordered after a frame by the flip's EOP interrupt alone. Ignored with
	// KYTY_FLIP_AHEAD=1, whose copy is queued before the frame's end of pipe and has only the implicit fence to wait for.
	static bool ExportExplicitSyncWanted() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_EXPORT_EXPLICIT_SYNC");
			if (v == nullptr || std::strcmp(v, "1") != 0) {
				return false;
			}
			const char* ahead = std::getenv("KYTY_FLIP_AHEAD");
			if (ahead != nullptr && std::strcmp(ahead, "1") == 0) {
				std::fprintf(stderr, "GemBacking: KYTY_NATIVE_GPU_EXPORT_EXPLICIT_SYNC=1 ignored: KYTY_FLIP_AHEAD=1 copies a frame "
				                     "before its end of pipe and needs the implicit fence\n");
				return false;
			}
			std::fprintf(stderr, "GemBacking: exported GTT buffers are explicit sync (KYTY_NATIVE_GPU_EXPORT_EXPLICIT_SYNC=1)\n");
			return true;
		}();
		return on;
	}

	// A cached GTT buffer (TTM zeroes it) exported as a dma-buf for CPU mappings and the presenter's dma-buf imports.
	// Implicit sync unless ExportExplicitSyncWanted().
	bool CreateBo(uint64_t size, Bo* out) const {
		if (m_kfd_memory) {
			return CreateKfdBo(size, out); // KFD memory cannot be explicit sync
		}
		const bool explicit_sync = ExportExplicitSyncWanted();
		union drm_amdgpu_gem_create c;
		std::memset(&c, 0, sizeof(c));
		c.in.bo_size      = size;
		c.in.alignment    = 2ull * 1024 * 1024;
		c.in.domains      = AMDGPU_GEM_DOMAIN_GTT;
		c.in.domain_flags = explicit_sync ? AMDGPU_GEM_CREATE_EXPLICIT_SYNC : 0u;
		int r             = Ioctl(DRM_IOCTL_AMDGPU_GEM_CREATE, &c);
		if (r == -EINVAL && explicit_sync) { // a kernel that refuses the flag: implicit sync, as without the switch
			static std::atomic<bool> told {false};
			if (!told.exchange(true)) {
				std::fprintf(stderr, "GemBacking: GEM_CREATE refused EXPLICIT_SYNC; exported buffers stay implicit sync\n");
			}
			std::memset(&c, 0, sizeof(c));
			c.in.bo_size   = size;
			c.in.alignment = 2ull * 1024 * 1024;
			c.in.domains   = AMDGPU_GEM_DOMAIN_GTT;
			r              = Ioctl(DRM_IOCTL_AMDGPU_GEM_CREATE, &c);
		}
		if (r != 0) {
			std::fprintf(stderr, "GemBacking: GEM_CREATE of %llu MiB failed: %s\n",
			             static_cast<unsigned long long>(size / (1024 * 1024)), std::strerror(-r));
			return false;
		}
		struct drm_prime_handle p;
		std::memset(&p, 0, sizeof(p));
		p.handle = c.out.handle;
		p.flags  = DRM_CLOEXEC | DRM_RDWR;
		r        = Ioctl(DRM_IOCTL_PRIME_HANDLE_TO_FD, &p);
		if (r != 0) {
			std::fprintf(stderr, "GemBacking: dma-buf export failed: %s\n", std::strerror(-r));
			GemClose(c.out.handle);
			return false;
		}
		VaJournal::NoteHandle(c.out.handle, VaJournal::cDmabuf);
		out->handle    = c.out.handle;
		out->dmabuf_fd = p.fd;
		return true;
	}

	// A block's buffer: always valid with AlwaysValidWanted() (no dma-buf), otherwise CreateBo.
	bool CreateBlockBo(uint64_t size, Bo* out, bool wc = false) const {
		if (!AlwaysValidWanted() || m_kfd_memory) {
			return CreateBo(size, out);
		}
		union drm_amdgpu_gem_create c;
		std::memset(&c, 0, sizeof(c));
		c.in.bo_size      = size;
		c.in.alignment    = 2ull * 1024 * 1024;
		c.in.domains      = AMDGPU_GEM_DOMAIN_GTT;
		c.in.domain_flags = AMDGPU_GEM_CREATE_VM_ALWAYS_VALID;
		// KYTY_NATIVE_GPU_BO_USWC=1 (experiment): write-combined for the CPU, so the GPU reaches the
		// block without snooping the CPU's caches, as the PS5 GPU reaches its "Garlic" memory. A cached
		// GTT buffer is snooped on every GPU access.
		static const bool uswc = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_BO_USWC");
			return v != nullptr && v[0] == '1';
		}();
		if (uswc || wc) {
			c.in.domain_flags |= AMDGPU_GEM_CREATE_CPU_GTT_USWC;
		}
		int r = Ioctl(DRM_IOCTL_AMDGPU_GEM_CREATE, &c);
		if (r != 0) {
			std::fprintf(stderr, "GemBacking: always-valid GEM_CREATE of %llu MiB failed: %s\n",
			             static_cast<unsigned long long>(size / (1024 * 1024)), std::strerror(-r));
			return false;
		}
		union drm_amdgpu_gem_mmap m;
		std::memset(&m, 0, sizeof(m));
		m.in.handle = c.out.handle;
		if ((r = Ioctl(DRM_IOCTL_AMDGPU_GEM_MMAP, &m)) != 0) {
			std::fprintf(stderr, "GemBacking: GEM_MMAP failed: %s\n", std::strerror(-r));
			GemClose(c.out.handle);
			return false;
		}
		out->handle       = c.out.handle;
		out->mmap_offset  = m.out.addr_ptr;
		out->always_valid = true;
		NoteAlwaysValidHandle(c.out.handle, true);
		VaJournal::NoteHandle(c.out.handle, VaJournal::cBlock);
		return true;
	}

	// A carve's buffer: VRAM, never GTT, so it scans out without amdgpu.sg_display. Contiguous from the
	// start, so the display's pin at a flip never has to move it (a pin that fails makes gamescope abort);
	// CPU-visible for the views and the alias slot; explicit sync, as the PS5 shows a buffer: a flip is
	// queued only after the title's release, and the title waits through labels. With implicit sync every
	// CS listing the buffer would add a write fence that gamescope waits for before it latches the frame.
	// A render-node buffer, not KFD memory, which cannot be explicit sync. Exported like CreateBo.
	bool CreateScanoutBo(uint64_t size, Bo* out) const {
		union drm_amdgpu_gem_create c;
		std::memset(&c, 0, sizeof(c));
		c.in.bo_size         = size;
		c.in.alignment       = 2ull * 1024 * 1024;
		c.in.domains         = AMDGPU_GEM_DOMAIN_VRAM;
		// VRAM_CONTIGUOUS is the kernel's own flag: GEM_CREATE refuses it from userspace (EINVAL). The display's pin
		// places the buffer where scan-out needs it.
		// KYTY_CARVE_IMPLICIT_SYNC=1 (diagnostic, exactly "1"): the buffer is made without EXPLICIT_SYNC, so CS jobs listing
		// it are ordered by the kernel's implicit sync as the GTT blocks are. Measures what the flag does to frame pacing.
		static const bool implicit = [] {
			const char* v  = std::getenv("KYTY_CARVE_IMPLICIT_SYNC");
			const bool  on = v != nullptr && v[0] == '1' && v[1] == '\0';
			if (on) {
				std::fprintf(stderr, "GemBacking: KYTY_CARVE_IMPLICIT_SYNC=1: carved and scan-out buffers are implicit sync\n");
			}
			return on;
		}();
		const uint64_t wants = AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED | (implicit ? 0u : AMDGPU_GEM_CREATE_EXPLICIT_SYNC);
		c.in.domain_flags    = wants;
		int r                = Ioctl(DRM_IOCTL_AMDGPU_GEM_CREATE, &c); // the kernel zeroes `c.in` and returns `c.out`
		if (r != 0) {
			std::fprintf(stderr, "GemBacking: VRAM scan-out GEM_CREATE of %llu KiB failed: %s; the display buffer stays in GTT\n",
			             static_cast<unsigned long long>(size >> 10u), std::strerror(-r));
			return false;
		}
		// What the kernel made of it: on this APU every VRAM buffer reports GTT among its domains too (where
		// it may be evicted to, and where GEM_CREATE falls back to when VRAM is short), and CPU_ACCESS_REQUIRED
		// is dropped because all of the VRAM is CPU-visible (probe 1.11: so even for 256 KiB). The display's pin
		// moves the buffer into VRAM for scan-out. A buffer without VRAM among its domains or without explicit sync
		// is not kept.
		struct drm_amdgpu_gem_create_in created;
		struct drm_amdgpu_gem_op        op;
		std::memset(&created, 0, sizeof(created));
		std::memset(&op, 0, sizeof(op));
		op.handle            = c.out.handle;
		op.op                = AMDGPU_GEM_OP_GET_GEM_CREATE_INFO;
		op.value             = reinterpret_cast<uintptr_t>(&created);
		if ((r = Ioctl(DRM_IOCTL_AMDGPU_GEM_OP, &op)) != 0 || (created.domains & AMDGPU_GEM_DOMAIN_VRAM) == 0 ||
		    (!implicit && (created.domain_flags & AMDGPU_GEM_CREATE_EXPLICIT_SYNC) == 0)) {
			std::fprintf(stderr, "GemBacking: VRAM scan-out buffer of %llu KiB not available (domains 0x%llx, flags 0x%llx%s%s); the "
			                     "display buffer stays in GTT\n",
			             static_cast<unsigned long long>(size >> 10u), static_cast<unsigned long long>(created.domains),
			             static_cast<unsigned long long>(created.domain_flags), r != 0 ? ", GEM_OP: " : "", r != 0 ? std::strerror(-r) : "");
			GemClose(c.out.handle);
			return false;
		}
		struct drm_prime_handle p;
		std::memset(&p, 0, sizeof(p));
		p.handle = c.out.handle;
		p.flags  = DRM_CLOEXEC | DRM_RDWR;
		if ((r = Ioctl(DRM_IOCTL_PRIME_HANDLE_TO_FD, &p)) != 0) {
			std::fprintf(stderr, "GemBacking: dma-buf export of a scan-out buffer failed: %s\n", std::strerror(-r));
			GemClose(c.out.handle);
			return false;
		}
		VaJournal::NoteHandle(c.out.handle, VaJournal::cScanout);
		out->handle    = c.out.handle;
		out->dmabuf_fd = p.fd;
		return true;
	}

	// A GTT carve's buffer (KYTY_PRESENT_IMPORT_GTT): as CreateScanoutBo, but in GTT, for the presenter's imports, which
	// need the display buffer in one buffer object and never scan it out. Cached GTT like the block buffers.
	bool CreateCarveGttBo(uint64_t size, Bo* out) const {
		static const bool implicit = [] {
			const char* v = std::getenv("KYTY_CARVE_IMPLICIT_SYNC");
			return v != nullptr && v[0] == '1' && v[1] == '\0';
		}();
		union drm_amdgpu_gem_create c;
		std::memset(&c, 0, sizeof(c));
		c.in.bo_size      = size;
		c.in.alignment    = 2ull * 1024 * 1024;
		c.in.domains      = AMDGPU_GEM_DOMAIN_GTT;
		c.in.domain_flags = implicit ? 0u : AMDGPU_GEM_CREATE_EXPLICIT_SYNC;
		int r             = Ioctl(DRM_IOCTL_AMDGPU_GEM_CREATE, &c);
		if (r != 0) {
			std::fprintf(stderr, "GemBacking: GTT carve GEM_CREATE of %llu KiB failed: %s; the display buffer is not carved\n",
			             static_cast<unsigned long long>(size >> 10u), std::strerror(-r));
			return false;
		}
		struct drm_prime_handle p;
		std::memset(&p, 0, sizeof(p));
		p.handle = c.out.handle;
		p.flags  = DRM_CLOEXEC | DRM_RDWR;
		if ((r = Ioctl(DRM_IOCTL_PRIME_HANDLE_TO_FD, &p)) != 0) {
			std::fprintf(stderr, "GemBacking: dma-buf export of a GTT carve failed: %s\n", std::strerror(-r));
			GemClose(c.out.handle);
			return false;
		}
		VaJournal::NoteHandle(c.out.handle, VaJournal::cScanout);
		out->handle    = c.out.handle;
		out->dmabuf_fd = p.fd;
		return true;
	}

	// KYTY_DIRECT_PRESENT_VRAM_MIB (default 160): what the carves may take of VRAM together. Measured with
	// ASTRO BOT running, 512 MiB of CPU-visible VRAM had 473 MiB in use, ~364 MiB of it Kyty's own Vulkan
	// allocations and ~160 MiB Xwayland's, none pinned (TTM moves them to GTT when VRAM runs short), so the
	// rule is this cap alone. A refusal leaves the buffer in GTT, presented through Vulkan.
	static uint64_t CarveBudget() {
		static const uint64_t budget = [] {
			const char* v = std::getenv("KYTY_DIRECT_PRESENT_VRAM_MIB");
			return (v != nullptr && v[0] != '\0' ? std::strtoull(v, nullptr, 0) : 160ull) << 20u;
		}();
		return budget;
	}

	bool VramHeapUnlocked(uint64_t* usable, uint64_t* used) const {
		struct drm_amdgpu_memory_info mem;
		struct drm_amdgpu_info        request;
		std::memset(&mem, 0, sizeof(mem));
		std::memset(&request, 0, sizeof(request));
		request.return_pointer = reinterpret_cast<uintptr_t>(&mem);
		request.return_size    = sizeof(mem);
		request.query          = AMDGPU_INFO_MEMORY;
		if (Ioctl(DRM_IOCTL_AMDGPU_INFO, &request) != 0) {
			return false;
		}
		if (usable != nullptr) {
			*usable = mem.cpu_accessible_vram.usable_heap_size;
		}
		if (used != nullptr) {
			*used = mem.cpu_accessible_vram.heap_usage;
		}
		return true;
	}

	// Maps bytes [inner, inner + len) of `bo` (of `bo_size` bytes) at exactly `dst` with `prot`,
	// replacing whatever was there. A dma-buf maps from any page offset; an always-valid buffer is
	// mapped whole elsewhere, the piece moved to `dst` (one mremap, atomic for other threads) and the
	// rest unmapped. Safe on the mover thread.
	// KYTY_GEM_MAPBO_PREFIX=1 (off by default; superkeka's 6068915c8): an always-valid buffer is mapped only up to the
	// piece's end (DRM maps a buffer from its start, not necessarily whole), straight at `dst` when the piece starts it,
	// and only the bytes before the piece are unmapped again: one mmap and no munmap for a piece at the buffer's start,
	// instead of mapping, and then unmapping, all of a 16 MiB block for every view. Read once, logged once when on.
	static bool MapBoPrefixOn() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_GEM_MAPBO_PREFIX");
			const bool  r = v != nullptr && v[0] == '1';
			if (r) {
				std::fprintf(stderr, "GemBacking: KYTY_GEM_MAPBO_PREFIX=1: CPU views of always-valid buffers map up to the piece's end only\n");
			}
			return r;
		}();
		return on;
	}
	bool MapBoPiece(const Bo& bo, uint64_t bo_size, uint64_t inner, uint64_t len, int prot, void* dst) const {
		if (bo.dmabuf_fd >= 0) {
			return ::mmap(dst, len, prot, MAP_SHARED | MAP_FIXED, bo.dmabuf_fd, static_cast<off_t>(inner)) == dst;
		}
		if (MapBoPrefixOn()) {
			if (inner + len > bo_size || inner + len < inner) {
				return false;
			}
			if (inner == 0) {
				return ::mmap(dst, len, prot, MAP_SHARED | MAP_FIXED, m_drm_fd, static_cast<off_t>(bo.mmap_offset)) == dst;
			}
			auto* prefix =
			    static_cast<uint8_t*>(::mmap(nullptr, inner + len, prot, MAP_SHARED, m_drm_fd, static_cast<off_t>(bo.mmap_offset)));
			if (prefix == MAP_FAILED) {
				return false;
			}
			const bool moved = ::mremap(prefix + inner, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, dst) == dst;
			::munmap(prefix, inner);
			if (!moved) {
				::munmap(prefix + inner, len);
			}
			return moved;
		}
		auto* whole =
		    static_cast<uint8_t*>(::mmap(nullptr, bo_size, prot, MAP_SHARED, m_drm_fd, static_cast<off_t>(bo.mmap_offset)));
		if (whole == MAP_FAILED) {
			return false;
		}
		const bool moved = ::mremap(whole + inner, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, dst) == dst;
		if (inner != 0) {
			::munmap(whole, inner);
		}
		if (inner + len < bo_size) {
			::munmap(whole + inner + len, bo_size - inner - len);
		}
		if (!moved) {
			::munmap(whole + inner, len);
		}
		return moved;
	}

	// The whole of `bo` read-write at an address of the kernel's choice, or nullptr.
	[[nodiscard]] uint8_t* MapBoWhole(const Bo& bo, uint64_t bo_size) const {
		void* p = ::mmap(nullptr, bo_size, PROT_READ | PROT_WRITE, MAP_SHARED, bo.dmabuf_fd >= 0 ? bo.dmabuf_fd : m_drm_fd,
		                 static_cast<off_t>(bo.dmabuf_fd >= 0 ? 0 : bo.mmap_offset));
		return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
	}

	void RetireBoUnlocked(Bo& bo) {
		WinFlushGpuUnlocked(); // queued ops may still name it
		if (!m_kfd_queues_used.load(std::memory_order_acquire)) {
			VaJournal::Retire(bo.handle, VaChanges());
			CloseBo(bo);
			return;
		}
		VaJournal::Retire(bo.handle, VaChanges());
		m_retired.emplace_back(VaChanges(), bo);
		m_has_retired.store(true, std::memory_order_release);
		bo = Bo {};
	}
	void CloseBo(Bo& bo) const {
		if (bo.dmabuf_fd >= 0) {
			m_dmabuf_gen.fetch_add(1, std::memory_order_release); // KYTY_GEM_DMABUF_CACHE: a kept answer may hold this fd
			::close(bo.dmabuf_fd);
		}
		if (bo.handle != 0) {
			GemClose(bo.handle);
		}
		if (bo.kfd_handle != 0) {
			struct kfd_ioctl_unmap_memory_from_gpu_args um {};
			um.handle               = bo.kfd_handle;
			um.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&m_kfd_gpu);
			um.n_devices            = 1;
			if (KfdIoctl(AMDKFD_IOC_UNMAP_MEMORY_FROM_GPU, &um) == 0) {
				m_va_issued.fetch_add(1, std::memory_order_release);
			}
			struct kfd_ioctl_free_memory_of_gpu_args fr {};
			fr.handle = bo.kfd_handle;
			KfdIoctl(AMDKFD_IOC_FREE_MEMORY_OF_GPU, &fr);
		}
		bo = Bo {};
	}

	// Calls cb(buffer, its size, offset in it, resident, carved, offset from `offset`, length) for each
	// piece of backing range [offset, offset + size), split at block and carve boundaries: a carved piece
	// gives its carve's buffer (resident and carved), any other its block's buffer (an empty Bo when the
	// block is not resident). Stops at the first false. The caller holds m_lock.
	template <typename Cb>
	bool ForEachBackingPiece(uint64_t offset, uint64_t size, Cb&& cb) const {
		uint64_t done = 0;
		while (done < size) {
			const uint64_t at   = offset + done;
			uint64_t       part = size - done;
			auto           next = m_carves.upper_bound(at);
			if (next != m_carves.begin() && at < std::prev(next)->first + std::prev(next)->second.size) {
				const auto& [start, carve] = *std::prev(next);
				part                       = std::min(part, start + carve.size - at);
				if (!cb(carve.bo, carve.size, at - start, true, true, done, part)) {
					return false;
				}
			} else {
				const uint64_t index = at / BlockSize();
				const uint64_t inner = at - index * BlockSize();
				const Block&   block = m_blocks[index];
				part                 = std::min(part, block.size - inner);
				if (next != m_carves.end()) {
					part = std::min(part, next->first - at);
				}
				if (!cb(block.bo, block.size, inner, block.resident, false, done, part)) {
					return false;
				}
			}
			done += part;
		}
		return true;
	}

	// The carve holding backing offset `offset`, or m_carves.end().
	[[nodiscard]] std::map<uint64_t, Carve>::const_iterator FindCarveUnlocked(uint64_t offset) const {
		auto it = m_carves.upper_bound(offset);
		if (it == m_carves.begin()) {
			return m_carves.end();
		}
		--it;
		return offset < it->first + it->second.size ? it : m_carves.end();
	}
	[[nodiscard]] std::map<uint64_t, Carve>::iterator FindCarveUnlocked(uint64_t offset) {
		auto it = m_carves.upper_bound(offset);
		if (it == m_carves.begin()) {
			return m_carves.end();
		}
		--it;
		return offset < it->first + it->second.size ? it : m_carves.end();
	}

	// True when some carve overlaps backing range [offset, offset + size).
	[[nodiscard]] bool CarveOverlapsUnlocked(uint64_t offset, uint64_t size) const {
		auto it = m_carves.lower_bound(offset);
		if (it != m_carves.end() && it->first < offset + size) {
			return true;
		}
		return it != m_carves.begin() && std::prev(it)->first + std::prev(it)->second.size > offset;
	}

	// Calls cb(start, length) for each part of backing range [offset, offset + size) outside every carve.
	template <typename Cb>
	void ForEachUncarvedUnlocked(uint64_t offset, uint64_t size, Cb&& cb) const {
		if (m_carves.empty()) {
			cb(offset, size);
			return;
		}
		const uint64_t end = offset + size;
		uint64_t       at  = offset;
		auto           it  = m_carves.upper_bound(offset);
		if (it != m_carves.begin()) {
			--it;
		}
		for (; it != m_carves.end() && it->first < end && at < end; ++it) {
			const uint64_t cs = it->first;
			const uint64_t ce = it->first + it->second.size;
			if (ce <= at) {
				continue;
			}
			if (cs > at) {
				cb(at, cs - at);
			}
			at = std::max(at, ce);
		}
		if (at < end) {
			cb(at, end - at);
		}
	}

	// The backing offset `*backing` behind guest [vaddr, vaddr + size) when views map all of it, in order,
	// onto one contiguous backing range. The caller holds m_lock.
	bool ResolveContiguousUnlocked(uint64_t vaddr, uint64_t size, uint64_t* backing) const {
		uint64_t b          = 0;
		uint64_t next       = vaddr;
		bool     first      = true;
		bool     contiguous = true;
		ForEachViewOverlap(vaddr, size, [&](uint64_t, uint64_t guest, uint64_t at, uint64_t len) {
			if (first) {
				b     = at;
				first = false;
			}
			if (guest != next || at != b + (guest - vaddr)) {
				contiguous = false;
			}
			next = guest + len;
		});
		if (first || !contiguous || next != vaddr + size) {
			return false;
		}
		*backing = b;
		return true;
	}

	// KYTY_GEM_LOCKFREE_READ=1 (off by default; superkeka's 6068915c8, readers part): ReadGuest, TryReadGuest,
	// GuestViewRange and AliasSpan find the view in the mapping index (its own short mutex) instead of under m_lock, so
	// they never queue behind a mapping call, a promotion or a window flush. A view the index has not published yet
	// (BindView's page-table wait) or an address in none falls back to the locked lookup, as before. The alias stays
	// mapped for the backing's life; the bytes read are those of the view as the index had it a moment before (as
	// GuestViewRange's readers always saw them after the lock was dropped).
	static bool LockfreeRead() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_GEM_LOCKFREE_READ");
			const bool  r = v != nullptr && v[0] == '1';
			if (r) {
				std::fprintf(stderr, "GemBacking: KYTY_GEM_LOCKFREE_READ=1: guest reads look views up without the backing lock\n");
			}
			return r;
		}();
		return on;
	}
	// The alias bytes of the published view holding `vaddr`, its guest range in [*lo, *hi); nullptr when none.
	[[nodiscard]] const uint8_t* LockfreeView(uint64_t vaddr, uint64_t* lo, uint64_t* hi) const {
		const auto a = m_mapping_index.LookupDirect(vaddr);
		if (!a.backed || m_alias == nullptr || a.backing + (a.end - a.begin) > m_size) {
			return nullptr;
		}
		*lo = a.begin;
		*hi = a.end;
		return m_alias + a.backing;
	}

	// KYTY_GEM_PENDING_INDEX=1 (off by default; txjc's #66, 63a114cdb, in superkeka/KytyPS5-Native): a BindView or
	// BindExternal whose page-table update is waited for (VA_DEFER=0, a carve, an external range, which never defers)
	// waits without m_lock, and inside a DeferVaSync scope leaves the wait to the scope's end (one wait for the scope's
	// binds, as for the calls that settle when they leave). Its ranges reach the mapping index only once the update
	// landed: until then they wait in m_pending_*, and every Erase or Replace of the index meanwhile clips them, so a
	// bind whose wait ends after an unbind of part of its range cannot bring the unbound part back. A call left to the
	// KFD submissions (VA_DEFER) publishes at once, as before. Not with the VM completion experiments, which wait
	// unlocked their own way. Read once.
	static bool PendingIndexOn() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_GEM_PENDING_INDEX");
			const bool  r = v != nullptr && v[0] == '1' && !VmCompletionWanted();
			if (r) {
				std::fprintf(stderr, "GemBacking: KYTY_GEM_PENDING_INDEX=1: binds wait for their page-table update without the backing "
				                     "lock and publish their ranges after it\n");
			}
			return r;
		}();
		return on;
	}
	struct PendingMapping {
		GpuMappingIndex::Range range {};
		uint64_t               point = 0; // the page-table update it waits for
	};
	using PendingMap = std::map<uint64_t, PendingMapping>; // begin -> range; disjoint per kind
	PendingMap& PendingForUnlocked(GpuMappingIndex::Kind kind) const {
		return kind == GpuMappingIndex::Kind::Direct ? m_pending_direct : m_pending_external;
	}
	// Under m_lock: clips the pending ranges of `kind` to outside [begin, end); a clipped Direct tail keeps its backing.
	void ErasePendingUnlocked(GpuMappingIndex::Kind kind, uint64_t begin, uint64_t end) const {
		auto& pending = PendingForUnlocked(kind);
		if (pending.empty() || begin >= end) {
			return;
		}
		auto it = pending.upper_bound(begin);
		if (it != pending.begin()) {
			--it;
		}
		while (it != pending.end() && it->first < end) {
			const PendingMapping old = it->second;
			if (old.range.end <= begin) {
				++it;
				continue;
			}
			it = pending.erase(it);
			if (old.range.begin < begin) {
				auto head = old;
				head.range.end = begin;
				pending.emplace(head.range.begin, head);
			}
			if (old.range.end > end) {
				auto tail = old;
				tail.range.begin   = end;
				tail.range.backing = old.range.backing + (end - old.range.begin);
				pending.emplace(end, tail);
			}
		}
		m_has_pending = !m_pending_direct.empty() || !m_pending_external.empty();
	}
	// Under m_lock: every change of the mapping index goes through these two, so pending ranges are clipped by it.
	void EraseMappingIndexUnlocked(GpuMappingIndex::Kind kind, uint64_t begin, uint64_t end) const {
		if (m_has_pending) {
			ErasePendingUnlocked(kind, begin, end);
		}
		m_mapping_index.Erase(kind, begin, end);
	}
	void ReplaceMappingIndexUnlocked(GpuMappingIndex::Kind kind, const GpuMappingIndex::Range& range) const {
		if (m_has_pending) {
			ErasePendingUnlocked(kind, range.begin, range.end);
		}
		m_mapping_index.Replace(kind, range);
	}
	void QueuePendingMappingUnlocked(GpuMappingIndex::Kind kind, const GpuMappingIndex::Range& range, uint64_t point) const {
		if (range.begin >= range.end) {
			return;
		}
		ErasePendingUnlocked(kind, range.begin, range.end);
		PendingForUnlocked(kind).emplace(range.begin, PendingMapping {range, point});
		m_has_pending = true;
	}
	// After the wait for `point`: the pending ranges waiting for it or an earlier update go to the index (updates land in
	// order). Takes m_lock. The table holds only the ranges of calls whose wait is under way (or of a DeferVaSync scope's
	// binds, at most its 64 maps' pieces): each publishes its own before it returns.
	void PublishPendingMappings(uint64_t point) const {
		GemLockSite                 gem_lock_site(__func__);
		std::lock_guard<TimedMutex> lock(m_lock);
		if (!m_has_pending) {
			return;
		}
		for (auto* pending: {&m_pending_direct, &m_pending_external}) {
			const auto kind = pending == &m_pending_direct ? GpuMappingIndex::Kind::Direct : GpuMappingIndex::Kind::External;
			for (auto it = pending->begin(); it != pending->end();) {
				if (it->second.point <= point) {
					m_mapping_index.Replace(kind, it->second.range);
					it = pending->erase(it);
				} else {
					++it;
				}
			}
		}
		m_has_pending = !m_pending_direct.empty() || !m_pending_external.empty();
	}
	// The end of BindView / BindExternal with KYTY_GEM_PENDING_INDEX, under m_lock: when the call's update is waited for
	// (not left to the KFD submissions), its `ranges` wait for it in m_pending_*, and the wait runs without m_lock, or at
	// the DeferVaSync scope's end. True when it took over the end (VaSync is done; the lock may be released); false: the
	// caller ends as without the switch. A call that made a translation stale (MarkVaStale since `changes0`) marks it
	// again once the update landed: a KFD submission that flushed meanwhile may have flushed before it.
	bool PendingFinishUnlocked(VaSync& va_sync, std::unique_lock<TimedMutex>& lock, GpuMappingIndex::Kind kind,
	                           const std::vector<GpuMappingIndex::Range>& ranges, uint64_t changes0) const {
		va_sync.FlushWin();
		if (!va_sync.on || m_va_syncobj == 0 || m_va_point == va_sync.start || (va_sync.defer && VaDeferWanted())) {
			return false;
		}
		const uint64_t point = m_va_point;
		const bool     stale = VaChanges() != changes0;
		for (const auto& r: ranges) {
			QueuePendingMappingUnlocked(kind, r, point);
		}
		va_sync.on = false;
		if (auto& d = DeferredVa(); d.depth != 0 && d.gem == this) {
			d.point     = std::max(d.point, point);
			d.defer_all = d.defer_all && va_sync.defer;
			d.stale     = d.stale || stale;
			return true; // published at the scope's end (DeferVaSync::Flush)
		}
		lock.unlock();
		SettleVa(point, va_sync.defer, false);
		if (stale) {
			MarkVaStale();
		}
		PublishPendingMappings(point);
		return true;
	}

	[[nodiscard]] std::map<uint64_t, View>::const_iterator FindViewUnlocked(uint64_t vaddr) const {
		auto it = m_views.upper_bound(vaddr);
		if (it == m_views.begin()) {
			return m_views.end();
		}
		--it;
		return vaddr < it->first + it->second.size ? it : m_views.end();
	}

	// Calls cb(view address, guest address, backing offset, length) for each piece of a view that
	// overlaps guest range [vaddr, vaddr + size).
	template <typename Cb>
	void ForEachViewOverlap(uint64_t vaddr, uint64_t size, Cb&& cb) const {
		const uint64_t end = vaddr + size;
		auto           it  = m_views.upper_bound(vaddr);
		if (it != m_views.begin()) {
			--it;
		}
		for (; it != m_views.end() && it->first < end; ++it) {
			const uint64_t s = std::max(it->first, vaddr);
			const uint64_t e = std::min(it->first + it->second.size, end);
			if (s < e) {
				cb(it->first, s, it->second.offset + (s - it->first), e - s);
			}
		}
	}

	// Forgets views in [vaddr, vaddr + size), keeping the parts of straddling views outside it.
	void EraseViewsUnlocked(uint64_t vaddr, uint64_t size) {
		EraseMappingIndexUnlocked(GpuMappingIndex::Kind::Direct, vaddr, vaddr + size);
		const uint64_t                            end = vaddr + size;
		std::vector<std::pair<uint64_t, View>>    keep;
		auto                                      it = m_views.upper_bound(vaddr);
		if (it != m_views.begin()) {
			--it;
		}
		while (it != m_views.end() && it->first < end) {
			const uint64_t vs = it->first;
			const uint64_t ve = vs + it->second.size;
			if (ve <= vaddr) {
				++it;
				continue;
			}
			const View view = it->second;
			IndexViewUnlocked(vs, view, false);
			it              = m_views.erase(it);
			if (vs < vaddr) {
				keep.emplace_back(vs, View {vaddr - vs, view.offset, view.gpu});
			}
			if (end < ve) {
				keep.emplace_back(end, View {ve - end, view.offset + (end - vs), view.gpu});
			}
		}
		for (const auto& [at, view]: keep) {
			SetViewUnlocked(at, view);
		}
	}

	// The host mappings (/proc/self/maps) at one moment, sorted, for asking about many ranges: a
	// title maps guest memory in many pieces (My First Gran Turismo: 17,000 mappings), and reading the
	// file once per guest view made promoting a block take a second or more.
	class HostMaps {
	public:
		HostMaps() {
			const int fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
			if (fd < 0) {
				return;
			}
			// Read straight into the string: this runs on guest threads too, whose stacks are guest memory
			// and small. A 64 KiB buffer here ran past a job thread's stack and wrote the maps text over the
			// title's memory (Demon's Souls: __stack_chk_fail, pointers holding "7fd5c..." text).
			std::string text;
			for (;;) {
				const size_t used = text.size();
				text.resize(used + 65536);
				const ssize_t n = ::read(fd, text.data() + used, 65536);
				text.resize(used + static_cast<size_t>(std::max<ssize_t>(n, 0)));
				if (n <= 0) {
					break;
				}
			}
			::close(fd);
			m_read = true;
			for (size_t pos = 0; pos < text.size();) {
				const size_t eol  = text.find('\n', pos);
				const char*  line = text.c_str() + pos;
				char*        next = nullptr;
				Entry        e;
				e.start = std::strtoull(line, &next, 16);
				if (next != nullptr && *next == '-') {
					e.end = std::strtoull(next + 1, &next, 16);
					if (next != nullptr && *next == ' ' && next[1] != '\0' && next[2] != '\0' && next[3] != '\0') {
						e.prot = (next[1] == 'r' ? PROT_READ : 0) | (next[2] == 'w' ? PROT_WRITE : 0) | (next[3] == 'x' ? PROT_EXEC : 0);
						m_entries.push_back(e);
					}
				}
				pos = eol == std::string::npos ? text.size() : eol + 1;
			}
		}
		// Calls cb(start, size, prot) for each host mapping overlapping [vaddr, vaddr + size). If maps
		// could not be read the whole range is reported read-write.
		template <typename Cb>
		void ForEach(uint64_t vaddr, uint64_t size, Cb&& cb) const {
			if (!m_read) {
				cb(vaddr, size, PROT_READ | PROT_WRITE);
				return;
			}
			const uint64_t end = vaddr + size;
			auto it = std::upper_bound(m_entries.begin(), m_entries.end(), vaddr, [](uint64_t v, const Entry& e) { return v < e.end; });
			for (; it != m_entries.end() && it->start < end; ++it) {
				const uint64_t cs = std::max<uint64_t>(it->start, vaddr);
				const uint64_t ce = std::min<uint64_t>(it->end, end);
				cb(cs, ce - cs, it->prot);
			}
		}

	private:
		struct Entry {
			uint64_t start = 0;
			uint64_t end   = 0;
			int      prot  = 0;
		};
		std::vector<Entry> m_entries; // /proc/self/maps lists them by address
		bool               m_read = false;
	};

	// Calls cb(start, size, prot) for each host mapping overlapping [vaddr, vaddr + size), from
	// /proc/self/maps, so a remap can keep the protection the guest (or Kyty's write tracking) set.
	// If maps cannot be read the whole range is reported read-write.
	template <typename Cb>
	static void ForEachHostProtection(uint64_t vaddr, uint64_t size, Cb&& cb) {
		HostMaps().ForEach(vaddr, size, std::forward<Cb>(cb));
	}

	// Calls cb(offset in block, length) for each data extent of block `index` in the memfd.
	template <typename Cb>
	void ForEachDataExtent(uint64_t index, Cb&& cb) const {
		const uint64_t start = index * BlockSize();
		const uint64_t end   = start + m_blocks[index].size;
		uint64_t       pos   = start;
		while (pos < end) {
			const off_t data = ::lseek(m_mem_fd, static_cast<off_t>(pos), SEEK_DATA);
			if (data < 0 || static_cast<uint64_t>(data) >= end) {
				break;
			}
			off_t hole = ::lseek(m_mem_fd, data, SEEK_HOLE);
			if (hole < 0 || static_cast<uint64_t>(hole) > end) {
				hole = static_cast<off_t>(end);
			}
			cb(static_cast<uint64_t>(data) - start, static_cast<uint64_t>(hole - data));
			pos = static_cast<uint64_t>(hole);
		}
	}

	struct MovePiece {
		uint64_t addr;
		uint64_t len;
		int      prot;
		uint64_t inner; // offset in the new buffer
	};
	// One memcpy of a move: `len` bytes from `from` (an old buffer's CPU mapping) to `dst` in the new buffer.
	struct CopySrc {
		const uint8_t* from;
		uint64_t       len;
		uint64_t       dst;
	};
	struct MoveJob {
		uint64_t               index   = UINT64_MAX; // the block whose memfd data extents are copied; UINT64_MAX none
		uint64_t               start   = 0;          // backing offset of that block
		uint64_t               size    = 0;          // bytes of the new buffer that are filled and mapped
		uint8_t*               bo_cpu  = nullptr;
		const Bo*              bo      = nullptr;    // the new buffer
		uint64_t               bo_size = 0;          // its size
		std::vector<CopySrc>   copies;               // from old buffers, when there were some
		std::vector<MovePiece> pieces;
		bool                   moved   = false;
		bool                   done    = false;
	};

	// The move proper: write-protect every CPU mapping of the bytes being moved, copy them into the new
	// buffer (from old buffers, and a block's data extents from the memfd), map everything onto the
	// buffer with its protection back. A guest write meanwhile faults and waits in WaitIfPromoting. It
	// runs on the mover thread, whose stack is ordinary host memory: a guest thread's stack can live in
	// the very block being moved (games allocate thread stacks in direct memory, and Kyty runs on guest
	// stacks), and a thread that write-protects its own stack faults on its next push and waits for
	// itself forever. Used for a block's promotion and for a display buffer's carve.
	void MoveBlock(MoveJob* job) const {
		// Direct reads into the bytes (DirectWriteEnter) finish first; new ones stay out until the move is done.
		s_mover_wants.fetch_add(1, std::memory_order_seq_cst);
		while (s_direct_writers.load(std::memory_order_seq_cst) != 0) {
			::sched_yield();
		}
		s_promoting.fetch_add(1, std::memory_order_acq_rel);
		for (const auto& p: job->pieces) {
			if ((p.prot & PROT_WRITE) != 0) {
				::mprotect(reinterpret_cast<void*>(p.addr), p.len, p.prot & ~PROT_WRITE);
			}
		}
		for (const auto& c: job->copies) {
			std::memcpy(job->bo_cpu + c.dst, c.from, c.len);
		}
		// pread rather than a mapping of the memfd, which would allocate pages for the holes; holes
		// stay zero in the buffer.
		if (job->index != UINT64_MAX) {
			ForEachDataExtent(job->index, [&](uint64_t at, uint64_t len) {
				uint64_t done = 0;
				while (done < len) {
					const ssize_t n = ::pread(m_mem_fd, job->bo_cpu + at + done, len - done,
					                          static_cast<off_t>(job->start + at + done));
					if (n <= 0) {
						break;
					}
					done += static_cast<uint64_t>(n);
				}
			});
		}
		bool moved = true;
		for (const auto& p: job->pieces) {
			void* const dst = reinterpret_cast<void*>(p.addr);
			moved = MapBoPiece(*job->bo, job->bo_size, p.inner, p.len, p.prot, dst) && moved;
		}
		job->moved = moved;
		s_promoting.fetch_sub(1, std::memory_order_acq_rel);
		s_mover_wants.fetch_sub(1, std::memory_order_seq_cst);
	}

	// Runs MoveBlock(job) on the mover thread (started on first use) and waits for it. Only this
	// waiting touches the caller's stack, and a write there that faults during the move just waits.
	void RunOnMover(MoveJob* job) {
		std::unique_lock<std::mutex> lock(m_mover_lock);
		if (!m_mover.joinable()) {
			m_mover = std::thread([this] {
				std::unique_lock<std::mutex> l(m_mover_lock);
				for (;;) {
					m_mover_cv.wait(l, [this] { return m_mover_job != nullptr || m_mover_stop; });
					if (m_mover_stop) {
						return;
					}
					MoveJob* j = m_mover_job;
					l.unlock();
					MoveBlock(j);
					l.lock();
					j->done     = true;
					m_mover_job = nullptr;
					m_mover_cv.notify_all();
				}
			});
		}
		m_mover_job = job;
		m_mover_cv.notify_all();
		m_mover_cv.wait(lock, [job] { return job->done; });
	}

	static uint64_t MapReserve() {
		static const uint64_t reserve = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_MAP_RESERVE_MIB");
			return (v != nullptr ? std::strtoull(v, nullptr, 0) : 512ull) << 20u;
		}();
		return reserve;
	}

	// True when `bytes` more of resident memory still leave MapReserve() of MemAvailable plus SwapFree. On the PS5 a game's
	// memory is its own and always resident; here the system shares the RAM, and its own pages (Steam's helpers,
	// gamescope, the desktop) can go to swap where the game's cannot, so free swap counts as room: a game falls back to
	// per-reference residency (the translator's per-draw references, for the rest of the game) only when RAM and swap
	// together run out, or when amdgpu refuses the buffer (the GTT limit). With MemAvailable alone, Demon's Souls stopped
	// at 12320 of 12688 MiB on 3.11 and ran on references, 28% of its frames over 20 ms while moving.
	static bool MapBudgetAllows(uint64_t bytes) {
		FILE* f = std::fopen("/proc/meminfo", "re");
		if (f == nullptr) {
			return true;
		}
		char               line[128];
		unsigned long long avail = 0;
		unsigned long long swap  = 0;
		bool               have  = false;
		while (std::fgets(line, sizeof(line), f) != nullptr) {
			unsigned long long v = 0;
			if (std::sscanf(line, "MemAvailable: %llu kB", &v) == 1) {
				avail = v;
				have  = true;
			} else if (std::sscanf(line, "SwapFree: %llu kB", &v) == 1) {
				swap = v;
			}
		}
		std::fclose(f);
		return !have || ((avail + swap) << 10u) >= bytes + MapReserve();
	}

	// Moves block `index` into a new buffer: from the memfd, or, for a resident block, from its old
	// buffer, which is freed (the caller has made sure the GPU no longer uses it). `exportable`: an
	// ordinary buffer with a dma-buf even when blocks are otherwise always valid.
	bool PromoteBlockUnlocked(uint64_t index, bool exportable = false) {
		VaJournal::Scope va_journal_scope(VaJournal::tPromote);
		const bool     dips = Common::DipRecorder::On();
		const uint64_t dip0 = dips ? Common::DipRecorder::Now() : 0;
		Block&         block = m_blocks[index];
		const uint64_t start = index * BlockSize();
		if (block.resident) { // a window maps only resident blocks: a promotion from the memfd moves no window piece
			WinSettleBackingUnlocked(start, block.size);
		}
		Bo             bo;
		const bool     wc = !exportable && GarlicWanted() && CoversRange(m_garlic, start, start + block.size);
		if (!(exportable ? CreateBo(block.size, &bo) : CreateBlockBo(block.size, &bo, wc))) {
			return false;
		}
		const uint64_t dip_made = dips ? Common::DipRecorder::Now() : 0;
		if (wc) {
			const uint64_t n = m_garlic_blocks.fetch_add(1, std::memory_order_relaxed) + 1;
			if ((n & (n - 1)) == 0) { // 1, 2, 4, ...: a few lines, not one per block
				std::fprintf(stderr, "GemBacking: %llu GPU-only blocks write-combined, no snoop (KYTY_NATIVE_GPU_GARLIC), %llu MiB\n",
				             static_cast<unsigned long long>(n), static_cast<unsigned long long>(n * BlockSize() >> 20u));
			}
		}
		uint8_t* bo_cpu   = MapBoWhole(bo, block.size);
		uint8_t* from_cpu = block.resident ? MapBoWhole(block.bo, block.size) : nullptr;
		if (bo_cpu == nullptr || (block.resident && from_cpu == nullptr)) {
			if (bo_cpu != nullptr) {
				::munmap(bo_cpu, block.size);
			}
			std::fprintf(stderr, "GemBacking: CPU map of block %llu failed: %s\n",
			             static_cast<unsigned long long>(index), std::strerror(errno));
			CloseBo(bo);
			return false;
		}
		// Every CPU mapping of the block: (address, length, protection, offset in block), the alias slot
		// first, then each guest view piece split at protection boundaries. Kept in a heap job: the
		// move runs on the mover thread and must not write to this thread's stack (see MoveBlock).
		uint64_t touched = 0; // bytes the CPU had written, the rest of the block is padding
		ForEachDataExtent(index, [&](uint64_t, uint64_t len) { touched += len; });
		auto job     = std::make_unique<MoveJob>();
		job->index   = index;
		job->start   = start;
		job->size    = block.size;
		job->bo_cpu  = bo_cpu;
		job->bo      = &bo;
		job->bo_size = block.size;
		if (from_cpu != nullptr) {
			job->copies.push_back(CopySrc {from_cpu, block.size, 0});
		}
		// Carved bytes of the block (a display buffer's, CarveGuestRange) are mapped from their carve and
		// stay so: the whole block is copied, those stale bytes included, but nothing maps them here.
		std::vector<std::pair<uint64_t, uint64_t>> gpu_pieces; // (guest address, offset in block)
		std::vector<uint64_t>                      gpu_lengths;
		ForEachUncarvedUnlocked(start, block.size, [&](uint64_t s, uint64_t len) {
			job->pieces.push_back(MovePiece {reinterpret_cast<uint64_t>(m_alias + s), len, PROT_READ | PROT_WRITE, s - start});
		});
		bool                  executable = false;
		std::optional<HostMaps> maps; // read once, at the first view of the block
		for (const auto& [view_addr, view]: ViewsOverlappingUnlocked(start, block.size)) {
			const uint64_t vs = std::max(view.offset, start);
			const uint64_t ve = std::min(view.offset + view.size, start + block.size);
			if (vs >= ve) {
				continue;
			}
			ForEachUncarvedUnlocked(vs, ve - vs, [&](uint64_t us, uint64_t ulen) {
				const uint64_t guest = view_addr + (us - view.offset);
				if (!maps) {
					maps.emplace();
				}
				maps->ForEach(guest, ulen, [&](uint64_t s, uint64_t len, int prot) {
					job->pieces.push_back(MovePiece {s, len, prot, us - start + (s - guest)});
					executable = executable || (prot & PROT_EXEC) != 0;
				});
				if (view.gpu) {
					gpu_pieces.emplace_back(guest, us - start);
					gpu_lengths.push_back(ulen);
				}
			});
		}
		// A dma-buf cannot be mapped executable: a block the guest runs code from stays in the memfd.
		if (executable) {
			std::fprintf(stderr, "GemBacking: block %llu holds executable views, not made resident\n",
			             static_cast<unsigned long long>(index));
			::munmap(bo_cpu, block.size);
			if (from_cpu != nullptr) {
				::munmap(from_cpu, block.size);
			}
			CloseBo(bo);
			block.code = true;
			return false;
		}
		const uint64_t dip_move = dips ? Common::DipRecorder::Now() : 0;
		RunOnMover(job.get());
		const uint64_t dip_moved = dips ? Common::DipRecorder::Now() : 0;
		const bool     moved     = job->moved;
		if (!moved) {
			std::fprintf(stderr, "GemBacking: remapping block %llu failed: %s\n",
			             static_cast<unsigned long long>(index), std::strerror(errno));
		}
		::munmap(bo_cpu, block.size);
		// GPU mappings of the block's views now map the buffer instead of the dummy (or the old buffer).
		for (size_t i = 0; i < gpu_pieces.size(); i++) {
			VaReplace(bo.handle, gpu_pieces[i].first, gpu_pieces[i].second, start + gpu_pieces[i].second, gpu_lengths[i]);
		}
		if (from_cpu != nullptr) {
			MarkVaStale(); // the GPU mappings moved from a buffer the GPU used
			::munmap(from_cpu, block.size);
			const bool old_listed = !block.bo.always_valid;
			RetireBoUnlocked(block.bo);
			block.bo = bo;
			m_handles_gen.fetch_add(1, std::memory_order_release);
			if (old_listed || !bo.always_valid) {
				m_listed_handles_gen.fetch_add(1, std::memory_order_release);
			}
			std::fprintf(stderr, "GemBacking: block %llu moved to an exportable buffer\n", static_cast<unsigned long long>(index));
			return true;
		}
		::fallocate(m_mem_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(start),
		            static_cast<off_t>(block.size));
		block.bo       = bo;
		block.resident = true;
		m_handles_gen.fetch_add(1, std::memory_order_release);
		if (!bo.always_valid) {
			m_listed_handles_gen.fetch_add(1, std::memory_order_release);
		}
		if (index < m_block_resident_count) {
			m_block_resident[index].store(1, std::memory_order_release);
		}
		m_resident_bytes += block.size;
		m_touched_bytes += touched;
		if (dips) {
			Common::DipRecorder::Add(Common::DipRecorder::Kind::Block, dip0, index, dip_made - dip0, dip_moved - dip_move);
		}
		std::fprintf(stderr, "GemBacking: block %llu resident (%llu KiB written by the CPU), %llu MiB of guest memory in GTT\n",
		             static_cast<unsigned long long>(index), static_cast<unsigned long long>(touched >> 10u),
		             static_cast<unsigned long long>(m_resident_bytes / (1024 * 1024)));
		return true;
	}

	// Calls cb(start, size, writable, executable) for each readable host VMA slice overlapping [vaddr, vaddr+size),
	// read from /proc/self/maps. Guest memory is mapped at host VA == guest VA; `writable` is the
	// slice's host write permission. Unreadable slices (no-access or execute-only) are skipped, since a
	// userptr cannot fault them in. If maps cannot be read, the whole range is offered once as writable
	// and the caller's protection choice still applies.
	template <typename Cb>
	static void ForEachReadableSubrange(uint64_t vaddr, uint64_t size, Cb&& cb) {
		const uint64_t end  = vaddr + size;
		FILE*          maps = ::fopen("/proc/self/maps", "re");
		if (maps == nullptr) {
			cb(vaddr, size, true, false);
			return;
		}
		char line[512];
		while (std::fgets(line, sizeof(line), maps) != nullptr) {
			unsigned long long s = 0, e = 0;
			char               perms[8] = {0};
			if (std::sscanf(line, "%llx-%llx %7s", &s, &e, perms) != 3) {
				continue;
			}
			if (e <= vaddr || s >= end || perms[0] != 'r') {
				continue;
			}
			const uint64_t cs = std::max<uint64_t>(s, vaddr);
			const uint64_t ce = std::min<uint64_t>(e, end);
			if (cs < ce) {
				cb(cs, ce - cs, perms[1] == 'w', perms[2] == 'x');
			}
		}
		::fclose(maps);
	}

	// Registers [vaddr, vaddr + size) host pages as a userptr GEM buffer and maps it into the GPU VM
	// at vaddr. `gpu_write` selects a writable or read-only buffer and page mapping. Caller holds
	// m_lock and has already cleared any overlapping external binding.
	bool RegisterExternalUnlocked(uint64_t vaddr, uint64_t size, bool gpu_write,
	                              std::vector<GpuMappingIndex::Range>& pending) {
		VaJournal::Scope va_journal_scope(VaJournal::tExternal);
		// Lock the range's pages (KYTY_NATIVE_GPU_MLOCK_EXTERNAL=0 turns it off) (as they fault in) and keep khugepaged off them. A
		// userptr page that is migrated (compaction) or reclaimed invalidates the buffer, which stops the process's KFD
		// queues; their restore waits for the gfx job in flight, and that job may wait on a label only those queues
		// write: no progress until amdgpu's ring timeout. With vm.compact_unevictable_allowed=0 locked pages stay put.
		{
			static const bool lock_on = [] {
				const char* v = std::getenv("KYTY_NATIVE_GPU_MLOCK_EXTERNAL");
				if (v != nullptr && v[0] == '0') {
					return false;
				}
				struct rlimit rl {};
				if (::getrlimit(RLIMIT_MEMLOCK, &rl) == 0 && rl.rlim_cur != rl.rlim_max) {
					rl.rlim_cur = rl.rlim_max;
					::setrlimit(RLIMIT_MEMLOCK, &rl);
				}
				std::fprintf(stderr, "GemBacking: external ranges are locked in memory (KYTY_NATIVE_GPU_MLOCK_EXTERNAL=0 turns it off; memlock limit %lld MiB)\n",
				             rl.rlim_cur == RLIM_INFINITY ? -1ll : static_cast<long long>(rl.rlim_cur >> 20u));
				return true;
			}();
			if (lock_on) {
				static std::atomic<uint64_t> locked {0};
				static std::atomic<uint32_t> failed {0};
				::madvise(reinterpret_cast<void*>(vaddr), size, MADV_NOHUGEPAGE);
				if (::syscall(SYS_mlock2, vaddr, size, 1 /* MLOCK_ONFAULT */) != 0) {
					if (failed.fetch_add(1) < 8) {
						std::fprintf(stderr, "GemBacking: mlock of external 0x%llx (0x%llx) failed: %s\n", static_cast<unsigned long long>(vaddr),
						             static_cast<unsigned long long>(size), std::strerror(errno));
					}
				} else {
					const uint64_t before = locked.fetch_add(size);
					if ((before >> 26u) != ((before + size) >> 26u)) {
						std::fprintf(stderr, "GemBacking: %llu MiB of external ranges locked\n", static_cast<unsigned long long>((before + size) >> 20u));
					}
				}
			}
		}
		if (m_kfd_userptr) {
			// A KFD userptr buffer at its own guest VA: KFD keeps it valid (it stops its queues while the
			// CPU pages change), so a KFD queue reaches it and a render-node CS need not list it.
			struct kfd_ioctl_alloc_memory_of_gpu_args a {};
			a.va_addr     = vaddr;
			a.size        = size;
			a.mmap_offset = vaddr;
			a.gpu_id      = m_kfd_gpu;
			a.flags       = KFD_IOC_ALLOC_MEM_FLAGS_USERPTR | KFD_IOC_ALLOC_MEM_FLAGS_EXECUTABLE | KFD_IOC_ALLOC_MEM_FLAGS_NO_SUBSTITUTE |
			          (gpu_write ? KFD_IOC_ALLOC_MEM_FLAGS_WRITABLE : 0u);
			int r = KfdIoctl(AMDKFD_IOC_ALLOC_MEMORY_OF_GPU, &a);
			if (r == 0) {
				struct kfd_ioctl_map_memory_to_gpu_args mp {};
				mp.handle               = a.handle;
				mp.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&m_kfd_gpu);
				mp.n_devices            = 1;
				if ((r = KfdIoctl(AMDKFD_IOC_MAP_MEMORY_TO_GPU, &mp)) != 0) {
					struct kfd_ioctl_free_memory_of_gpu_args fr {};
					fr.handle = a.handle;
					KfdIoctl(AMDKFD_IOC_FREE_MEMORY_OF_GPU, &fr);
				}
			}
			if (r != 0) {
				std::fprintf(stderr, "GemBacking: KFD userptr 0x%llx (0x%llx, %s) failed: %s\n", static_cast<unsigned long long>(vaddr),
				             static_cast<unsigned long long>(size), gpu_write ? "rw" : "ro", std::strerror(-r));
				return false;
			}
			m_external.emplace(vaddr, External {vaddr + size, 0, gpu_write, a.handle});
			m_handles_gen.fetch_add(1, std::memory_order_release);
			m_va_issued.fetch_add(1, std::memory_order_release);
			pending.push_back({vaddr, vaddr + size, gpu_write});
			return true;
		}
		struct drm_amdgpu_gem_userptr u;
		std::memset(&u, 0, sizeof(u));
		u.addr  = vaddr;
		u.size  = size;
		// REGISTER tracks the range via mmu-notifier without pinning, like the chunk path; the pages
		// are faulted in (and re-faulted after a CPU write) when a submission validates them.
		u.flags = AMDGPU_GEM_USERPTR_REGISTER | (gpu_write ? 0u : AMDGPU_GEM_USERPTR_READONLY);
		if (Ioctl(DRM_IOCTL_AMDGPU_GEM_USERPTR, &u) != 0) {
			std::fprintf(stderr, "GemBacking: external GEM_USERPTR 0x%llx (0x%llx, %s) failed: %s\n",
			             static_cast<unsigned long long>(vaddr),
			             static_cast<unsigned long long>(size), gpu_write ? "rw" : "ro",
			             std::strerror(errno));
			return false;
		}
		const uint32_t flags =
		    gpu_write ? kRwxPageFlags : (AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_EXECUTABLE);
		VaJournal::NoteHandle(u.handle, VaJournal::cUserptr);
		bool over_prt = false;
		if (!PreSplitNetUnlocked(vaddr, size, over_prt) ||
		    ReplaceBufferPieceUnlocked(u.handle, vaddr, 0, size, flags, true) != 0) {
			GemClose(u.handle);
			return false;
		}
		if (over_prt) {
			MarkVaStale(); // a KFD queue may hold the PRT translations (zeros) of the hole
		}
		m_external.emplace(vaddr, External {vaddr + size, u.handle, gpu_write});
		m_handles_gen.fetch_add(1, std::memory_order_release);
		m_listed_handles_gen.fetch_add(1, std::memory_order_release);
		pending.push_back({vaddr, vaddr + size, gpu_write, VmCompletionWanted() && m_va_syncobj ? m_va_point : 0});
		return true;
	}

	// Unmaps and closes every external buffer overlapping [vaddr, vaddr + size), re-registering the
	// portions of a straddling buffer that fall outside the range as their own buffers (closing a GEM
	// handle unmaps all of its VA, so a survivor needs its own handle). Chunk mappings never appear in
	// m_external, so they are never touched. Caller holds m_lock.
	// Calls fn(start, size) for each part of [vaddr, vaddr + size) with no view and no external buffer;
	// with `gpu_only`, views not bound to the GPU yet count as holes (ForEachGpuHoleUnlocked).
	template <typename Fn>
	void ForEachHoleUnlocked(uint64_t vaddr, uint64_t size, Fn&& fn, bool gpu_only = false) const {
		const uint64_t                             end = vaddr + size;
		std::vector<std::pair<uint64_t, uint64_t>> used;
		auto collect = [&](uint64_t start, uint64_t stop) {
			if (stop > vaddr && start < end) {
				used.emplace_back(std::max(start, vaddr), std::min(stop, end));
			}
		};
		for (auto it = m_views.lower_bound(vaddr); it != m_views.begin();) {
			--it;
			if (!gpu_only || it->second.gpu) {
				collect(it->first, it->first + it->second.size);
			}
			break;
		}
		for (auto it = m_views.lower_bound(vaddr); it != m_views.end() && it->first < end; ++it) {
			if (!gpu_only || it->second.gpu) {
				collect(it->first, it->first + it->second.size);
			}
		}
		for (auto it = m_external.lower_bound(vaddr); it != m_external.begin();) {
			--it;
			collect(it->first, it->second.end);
			break;
		}
		for (auto it = m_external.lower_bound(vaddr); it != m_external.end() && it->first < end; ++it) {
			collect(it->first, it->second.end);
		}
		std::sort(used.begin(), used.end());
		uint64_t at = vaddr;
		for (const auto& [start, stop]: used) {
			if (start > at) {
				fn(at, start - at);
			}
			at = std::max(at, stop);
		}
		if (at < end) {
			fn(at, end - at);
		}
	}

	// The holes of [vaddr, vaddr + size) as the GPU sees them: MapView records a view (not bound yet) before BindView
	// maps it, so the plain walker would never find the range being bound as a hole. A view mapped again counts as a
	// hole too, though the GPU still maps the old one until BindView replaces it: a PRT pre-split there costs one GEM_VA.
	template <typename Fn>
	void ForEachGpuHoleUnlocked(uint64_t vaddr, uint64_t size, Fn&& fn) const {
		ForEachHoleUnlocked(vaddr, size, std::forward<Fn>(fn), true);
	}

	[[nodiscard]] bool PrtNetOnUnlocked() const {
		return std::any_of(m_net.begin(), m_net.end(), [](const auto& w) { return w.second != 0; });
	}

	// Calls fn(start, size) for the parts of [vaddr, vaddr + size) outside the PRT net's windows.
	template <typename Fn>
	void ForEachOutsideNetUnlocked(uint64_t vaddr, uint64_t size, Fn&& fn) const {
		std::vector<std::pair<uint64_t, uint64_t>> parts {{vaddr, vaddr + size}}; // [start, stop)
		for (const auto& [ws, wl]: m_net) {
			if (wl == 0) {
				continue;
			}
			std::vector<std::pair<uint64_t, uint64_t>> left;
			for (const auto& [lo, hi]: parts) {
				if (hi <= ws || lo >= ws + wl) {
					left.emplace_back(lo, hi);
					continue;
				}
				if (lo < ws) {
					left.emplace_back(lo, ws);
				}
				if (hi > ws + wl) {
					left.emplace_back(ws + wl, hi);
				}
			}
			parts = std::move(left);
		}
		for (const auto& [lo, hi]: parts) {
			fn(lo, hi - lo);
		}
	}

	// Calls fn(start, size) for the parts of [vaddr, vaddr + size) where a GPU hole reads zeros: the PRT apertures,
	// and with `net` the PRT net's windows; without `net`, the apertures' parts outside the net. Without a net: each
	// aperture in turn, as the holes were always mapped; with one: sorted and merged, so no range is mapped twice.
	template <typename Fn>
	void ForEachPrtRangeUnlocked(uint64_t vaddr, uint64_t size, bool net, Fn&& fn) const {
		const uint64_t                             end = vaddr + size;
		std::vector<std::pair<uint64_t, uint64_t>> parts; // [start, stop)
		auto clip = [&](uint64_t start, uint64_t len, auto&& add) {
			const uint64_t lo = std::max(start, vaddr);
			const uint64_t hi = std::min(start + len, end);
			if (len != 0 && lo < hi) {
				add(lo, hi);
			}
		};
		if (!PrtNetOnUnlocked()) {
			for (const auto& [start, len]: m_prt) {
				clip(start, len, [&](uint64_t lo, uint64_t hi) { fn(lo, hi - lo); });
			}
			return;
		}
		for (const auto& [start, len]: m_prt) {
			clip(start, len, [&](uint64_t lo, uint64_t hi) {
				if (net) {
					parts.emplace_back(lo, hi);
				} else {
					ForEachOutsideNetUnlocked(lo, hi - lo, [&](uint64_t s, uint64_t l) { parts.emplace_back(s, s + l); });
				}
			});
		}
		if (net) {
			for (const auto& [start, len]: m_net) {
				clip(start, len, [&](uint64_t lo, uint64_t hi) { parts.emplace_back(lo, hi); });
			}
		}
		std::sort(parts.begin(), parts.end());
		uint64_t lo = 0;
		uint64_t hi = 0;
		for (const auto& [s, e]: parts) {
			if (hi > lo && s <= hi) {
				hi = std::max(hi, e);
				continue;
			}
			if (hi > lo) {
				fn(lo, hi - lo);
			}
			lo = s;
			hi = e;
		}
		if (hi > lo) {
			fn(lo, hi - lo);
		}
	}

	// PRT mappings on the holes of [vaddr, vaddr + size) that lie in a PRT aperture, and with `net` in the PRT net.
	void MapNetHolesUnlocked(uint64_t vaddr, uint64_t size, bool net) const {
		VaJournal::Scope va_journal_scope(VaJournal::tNetHoles);
		ForEachPrtRangeUnlocked(vaddr, size, net, [&](uint64_t lo, uint64_t len) {
			ForEachHoleUnlocked(lo, len, [&](uint64_t hole, uint64_t hole_size) {
				VaOp(AMDGPU_VA_OP_REPLACE, 0, hole, 0, hole_size, AMDGPU_VM_PAGE_PRT);
			});
		});
	}

	// With the PRT net on, before a mapping of [vaddr, vaddr + size): every GPU hole piece in it that lies in the net or
	// in an aperture (PRT now) and is not 1 GiB aligned at both ends first gets a PRT REPLACE of exactly that piece.
	// A buffer REPLACE inside a huge PRT entry (1 GiB or 2 MiB) makes the kernel allocate child page tables, cleared
	// to 0, write only the new range, and switch the parent entry at the end of the ioctl, while the rest of the old
	// PRT mapping waits on prt_va's invalid list until the next CS ioctl or PRT op rewrites it: until then a KFD queue
	// touching the rest of that GiB faults (a CS job does not, its ioctl rewrites first). A PRT op rewrites the whole
	// list in its own ioctl, before the switch, and the buffer REPLACE that follows removes exactly its piece: no
	// remainder. KYTY_NATIVE_GPU_PRT_NET_SPLIT=0 leaves it out (probing only). Returns true when part of the range was
	// such a hole, which a KFD queue may have cached as PRT (the caller marks the VA stale). Off: nothing, false.
	// KYTY_NATIVE_GPU_PRESPLIT_EXACT=1: the pre-split below is needed only where a PRT mapping of the kernel's (prt_va's)
	// straddles an end of an individual buffer REPLACE: the buffer REPLACE then clips it, and the clipped remainder waits on prt_va's invalid
	// list (zeros in a new child page table) until a PRT op or a CS rewrites it. m_prt_pieces follows the kernel's own
	// pieces: a REPLACE or CLEAR clips every mapping it overlaps (amdgpu_vm_bo_clear_mappings keeps a cut piece's
	// before/after parts), a PRT REPLACE or MAP inserts its range, and the kernel never merges pieces. A bind whose ends
	// no PRT piece straddles removes whole pieces only: no remainder, so no pre-split.
	static bool PresplitExactWanted() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_PRESPLIT_EXACT");
			return v != nullptr && v[0] == '1';
		}();
		return on;
	}
	// After a GEM_VA the kernel accepted (VaOp).
	void TrackPrtPiecesUnlocked(uint32_t op, uint32_t handle, uint64_t vaddr, uint64_t size, uint32_t page_flags) const {
		if (!PresplitExactWanted() || size == 0) {
			return;
		}
		const uint64_t start = vaddr;
		const uint64_t end   = vaddr + size;
		if (op == AMDGPU_VA_OP_REPLACE || op == AMDGPU_VA_OP_CLEAR) {
			auto it = m_prt_pieces.lower_bound(start);
			if (it != m_prt_pieces.begin() && std::prev(it)->second > start) {
				--it;
			}
			bool     before = false, after = false;
			uint64_t before_start = 0, after_end = 0;
			while (it != m_prt_pieces.end() && it->first < end) {
				if (it->first < start) {
					before       = true;
					before_start = it->first;
				}
				if (it->second > end) {
					after     = true;
					after_end = it->second;
				}
				it = m_prt_pieces.erase(it);
			}
			if (before) {
				m_prt_pieces.emplace(before_start, start);
			}
			if (after) {
				m_prt_pieces.emplace(end, after_end);
			}
		} else if (op == AMDGPU_VA_OP_UNMAP && handle == 0) {
			m_prt_pieces.erase(start); // UNMAP removes the bo_va's mapping starting there
		}
		if ((op == AMDGPU_VA_OP_REPLACE || op == AMDGPU_VA_OP_MAP) && handle == 0 && (page_flags & AMDGPU_VM_PAGE_PRT) != 0) {
			m_prt_pieces[start] = end;
		}
	}
	// Carves, blocks and coherent subranges each produce separate REPLACE ioctls. Isolate just
	// the clipped parts of the PRT pieces at this ioctl's edges. Real buffers between those
	// pieces must stay mapped until the requested replacement. The backing lock covers both steps.
	// amdgpu V3 (replace-v3, amdgpu.bc250_prt_remainder=Y): a GEM_VA that clips a PRT mapping writes the clipped
	// remainder in the same ioctl, before the PDEs switch to new page tables, so no pre-split is needed.
	// KYTY_NATIVE_GPU_KERNEL_PRT_REMAINDER: 1 assume it (tests), 0 never; unset: read the module parameter.
	// amdgpu.bc250_prt_remainder_huge=Y (our kernel patch 0040): a GEM_VA that splits a huge PDE writes the kept part of
	// the window again itself, see KeptRemap().
	static bool KernelKeepsHugeRemainder() {
		static const bool on = [] {
			bool yes = false;
			if (FILE* f = std::fopen("/sys/module/amdgpu/parameters/bc250_prt_remainder_huge", "re"); f != nullptr) {
				char c = 0;
				yes    = std::fread(&c, 1, 1, f) == 1 && (c == 'Y' || c == '1');
				std::fclose(f);
			}
			std::fprintf(stderr, "GemBacking: kept part of a split 2 MiB entry: %s\n",
			             yes ? "amdgpu writes it again (bc250_prt_remainder_huge), no remap"
			                 : "remapped by Kyty (KYTY_NATIVE_GPU_KEPT_REMAP=0 turns that off)");
			return yes;
		}();
		return on;
	}
	static bool KernelPrtRemainder() {
		static const bool on = [] {
			bool        yes = false;
			const char* v   = std::getenv("KYTY_NATIVE_GPU_KERNEL_PRT_REMAINDER");
			if (v != nullptr && v[0] != '\0') {
				yes = v[0] == '1';
			} else if (FILE* f = std::fopen("/sys/module/amdgpu/parameters/bc250_prt_remainder", "re"); f != nullptr) {
				char c = 0;
				yes    = std::fread(&c, 1, 1, f) == 1 && (c == 'Y' || c == '1');
				std::fclose(f);
			}
			if (yes) {
				std::fprintf(stderr, "GemBacking: amdgpu writes clipped PRT remainders in the GEM_VA (bc250_prt_remainder): no PRT "
				                     "pre-splits (KYTY_NATIVE_GPU_KERNEL_PRT_REMAINDER=0 issues them)\n");
			}
			return yes;
		}();
		return on;
	}
	int PreparePrtReplaceUnlocked(uint64_t start, uint64_t size) const {
		if (size == 0 || size > UINT64_MAX - start) {
			return -EINVAL;
		}
		const uint64_t end = start + size;
		if (m_presplit_wait_pending) {
			// A prior PRT ioctl succeeded, so its split is already visible in the tracker.
			// A retry must still satisfy the strict fence that timed out on that call.
			if (!CompletePrtFence("presplit retry", start, size)) {
				return -ETIMEDOUT;
			}
			m_presplit_wait_pending = false;
		}
		auto first = m_prt_pieces.upper_bound(start);
		if (first != m_prt_pieces.begin() && std::prev(first)->second > start) {
			--first;
		}
		if (first == m_prt_pieces.end() || first->first >= end) {
			return 0;
		}

		const auto last = std::prev(m_prt_pieces.lower_bound(end));
		// Capture all ranges before issuing an ioctl, which may invalidate both iterators.
		std::array<std::pair<uint64_t, uint64_t>, 2> cuts {};
		size_t count = 0;
		if (first->first < start) {
			cuts[count++] = {start, std::min(first->second, end)};
		}
		if (last->second > end && (last != first || count == 0)) {
			cuts[count++] = {std::max(start, last->first), end};
		}
		if (count == 0 || KernelPrtRemainder()) {
			m_net_presplits_skipped.fetch_add(1, std::memory_order_relaxed);
			m_presplit_win_skipped.fetch_add(1, std::memory_order_relaxed);
			if (count != 0) {
				m_presplit_kernel.fetch_add(count, std::memory_order_relaxed); // the kernel writes these remainders
			}
			return 0;
		}
		VaJournal::Scope scope(VaJournal::tPreSplit);
		for (size_t i = 0; i < count; ++i) {
			const auto [lo, hi] = cuts[i];
			const int r = VaOp(AMDGPU_VA_OP_REPLACE, 0, lo, 0, hi - lo, AMDGPU_VM_PAGE_PRT);
			if (r != 0) {
				return r;
			}
			m_net_presplits.fetch_add(1, std::memory_order_relaxed);
			m_presplit_win_done.fetch_add(1, std::memory_order_relaxed);
			if (StrictPrtFence(lo, hi - lo) && !CompletePrtFence("presplit", lo, hi - lo)) {
				m_presplit_wait_pending = true;
				return -ETIMEDOUT;
			}
		}
		return 0;
	}
	bool PreSplitNetUnlocked(uint64_t vaddr, uint64_t size, bool& hole) const {
		VaJournal::Scope va_journal_scope(VaJournal::tPreSplit);
		if (!PrtNetOnUnlocked()) {
			return true;
		}
		constexpr uint64_t kGiB = 1ull << 30u;
		bool               ok = true;
		ForEachPrtRangeUnlocked(vaddr, size, true, [&](uint64_t lo, uint64_t len) {
			ForEachGpuHoleUnlocked(lo, len, [&](uint64_t s, uint64_t l) {
				hole = true;
				if (ok && !PresplitExactWanted() && PrtNetSplit() && ((s | (s + l)) & (kGiB - 1)) != 0) {
					if (VaOp(AMDGPU_VA_OP_REPLACE, 0, s, 0, l, AMDGPU_VM_PAGE_PRT) != 0) {
						ok = false;
						return;
					}
					m_net_presplits.fetch_add(1, std::memory_order_relaxed);
					m_presplit_win_done.fetch_add(1, std::memory_order_relaxed);
				}
			});
		});
		return ok;
	}

	void ClearExternalRangeUnlocked(uint64_t vaddr, uint64_t size, std::vector<GpuMappingIndex::Range>& pending) {
		VaJournal::Scope va_journal_scope(VaJournal::tCloseExternal);
		MarkVaStale();
		const uint64_t end = vaddr + size;

		std::vector<std::pair<uint64_t, External>> overlapping;
		auto                                       it = m_external.lower_bound(vaddr);
		if (it != m_external.begin()) {
			auto previous = std::prev(it);
			if (previous->second.end > vaddr) {
				it = previous;
			}
		}
		while (it != m_external.end() && it->first < end) {
			if (it->second.end > vaddr) {
				// CloseExternal frees the entire old buffer, including any surviving tails.
				// Invalidate it before that operation; publish re-registered tails with the caller.
				EraseMappingIndexUnlocked(GpuMappingIndex::Kind::External, it->first, it->second.end);
				const bool was_listed = it->second.handle != 0;
				overlapping.emplace_back(it->first, it->second);
				it = m_external.erase(it);
				m_handles_gen.fetch_add(1, std::memory_order_release);
				if (was_listed) {
					m_listed_handles_gen.fetch_add(1, std::memory_order_release);
				}
			} else {
				++it;
			}
		}

		for (const auto& [start, ext]: overlapping) {
			CloseExternal(start, ext);
			if (start < vaddr) {
				RegisterExternalUnlocked(start, vaddr - start, ext.writable, pending);
			}
			if (end < ext.end) {
				RegisterExternalUnlocked(end, ext.end - end, ext.writable, pending);
			}
		}
		// Again once the GEM_VAs above went in: whoever took the first mark for these updates (a stream's live VM flush
		// samples VaChanges before it asks the kernel) sees one more change after them, not one it already covered.
		if (!overlapping.empty()) {
			MarkVaStale();
		}
	}

	struct External {
		uint64_t end        = 0; // one past the last byte; start is the m_external key
		uint32_t handle     = 0; // the userptr GEM buffer; 0 for a KFD userptr buffer
		bool     writable   = false;
		uint64_t kfd_handle = 0;
	};

	void CloseExternal(uint64_t vaddr, const External& ext) const {
		VaJournal::Scope va_journal_scope(VaJournal::tCloseExternal);
		if (ext.kfd_handle != 0) {
			struct kfd_ioctl_unmap_memory_from_gpu_args um {};
			um.handle               = ext.kfd_handle;
			um.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&m_kfd_gpu);
			um.n_devices            = 1;
			if (KfdIoctl(AMDKFD_IOC_UNMAP_MEMORY_FROM_GPU, &um) == 0) {
				m_va_issued.fetch_add(1, std::memory_order_release);
			}
			struct kfd_ioctl_free_memory_of_gpu_args fr {};
			fr.handle = ext.kfd_handle;
			KfdIoctl(AMDKFD_IOC_FREE_MEMORY_OF_GPU, &fr);
			return;
		}
		const uint64_t len = ext.end - vaddr;
		if (InPrtNetUnlocked(vaddr, len)) {
			// Inside the PRT net the range goes back to PRT, as InstallPrtNet left it, not unmapped. The userptr buffer
			// is not always valid, so the kernel still syncs this to the VM's CS jobs, as it did the CLEAR.
			VaOp(AMDGPU_VA_OP_REPLACE, 0, vaddr, 0, len, AMDGPU_VM_PAGE_PRT);
			m_net_unmaps.fetch_add(1, std::memory_order_relaxed);
		} else {
			VaOp(AMDGPU_VA_OP_CLEAR, 0, vaddr, 0, len);
			if (PrtNetOnUnlocked()) { // a range across a window's edge: its part inside goes PRT
				std::vector<std::pair<uint64_t, uint64_t>> outside;
				ForEachOutsideNetUnlocked(vaddr, len, [&](uint64_t s, uint64_t l) { outside.emplace_back(s, s + l); });
				uint64_t at = vaddr;
				for (const auto& [s, e]: outside) {
					if (s > at) {
						VaOp(AMDGPU_VA_OP_REPLACE, 0, at, 0, s - at, AMDGPU_VM_PAGE_PRT);
					}
					at = e;
				}
				if (at < ext.end) {
					VaOp(AMDGPU_VA_OP_REPLACE, 0, at, 0, ext.end - at, AMDGPU_VM_PAGE_PRT);
				}
			}
		}
		GemClose(ext.handle);
	}

	int                           m_drm_fd = -1;
	uint32_t                      m_va_syncobj = 0;       // GEM_VA update fences (InitVaTimeline), 0 without
    mutable uint64_t m_va_point=0; // latest accepted VaOp, under backing lock
    mutable uint64_t m_va_next_point=0; // unique request sequence (including failures)
	mutable std::atomic<uint64_t> m_va_issued {0}; // VaIssued: m_va_point for readers without the backing lock
	mutable std::atomic<uint64_t> m_va_point_pub {0}; // m_va_point as stored, for readers without the backing lock
	// WaitVaLanded (KYTY_AMM_WAIT_AT_EVENTS): waits that needed the timeline, their time, and the ones that timed out.
	mutable std::atomic<uint64_t> m_va_event_wait_n {0}, m_va_event_wait_ns {0}, m_va_event_timeouts {0};
	// (bc250) Live VM flush (LiveVmFlush): -1 the kernel has none, 0 not tried, 1 it answered; and its statistics.
	mutable std::atomic<int>      m_live_flush {0};
	mutable std::atomic<uint64_t> m_lf_calls {0}, m_lf_waited {0}, m_lf_credited {0}, m_lf_timeouts {0}, m_lf_failed {0};
	mutable std::atomic<uint64_t> m_lf_ns {0}, m_lf_max_ns {0}, m_lf_vmids {0}, m_lf_errors_logged {0};
	// The successful calls' time split by whether the kernel waited for page-table updates still in flight.
	mutable std::atomic<uint64_t> m_lf_ns_waited {0}, m_lf_max_waited_ns {0}, m_lf_ns_immediate {0}, m_lf_max_immediate_ns {0};
	// (bc250) Deferred TLB flushes (VaOp, EndVaBatch): 0 unknown, 1 the kernel takes the flag, -1 it does not.
	mutable std::atomic<int> m_defer_support {0};
	struct DeferredOp {
		uint32_t op = 0, handle = 0, page_flags = 0;
		uint64_t vaddr = 0, offset = 0, size = 0;
	};
	mutable bool       m_defer_owed = false; // under m_lock: a deferred update's flush is still owed
	mutable DeferredOp m_defer_last {};      // under m_lock: the last deferred update, repeated to pay it
	mutable uint64_t   m_defer_ops = 0, m_defer_closes = 0;
    mutable VmCompletionTracker m_vm_completion;
    mutable std::atomic<uint64_t> m_unlocked_waits{0};
	mutable uint64_t              m_va_waits   = 0;       // WaitVaUpdates calls
	// Page-table update accounting (ReportVaStats every 10 s) and KYTY_NATIVE_GPU_VA_DEFER's points.
	mutable std::atomic<uint64_t> m_va_wait_ns {0}, m_va_wait_n {0}, m_va_wait_slow {0}, m_va_wait_max_us {0};
	mutable std::atomic<uint64_t> m_va_deferred_n {0}, m_va_kfd_wait_ns {0}, m_va_kfd_wait_n {0}, m_va_kfd_wait_slow {0};
	mutable std::atomic<uint64_t> m_va_kfd_timeouts {0};
	mutable std::atomic<uint64_t> m_va_deferred {0}; // the latest point a mapping call left for the GPU's next KFD submission
	mutable std::atomic<uint64_t> m_va_landed {0};   // the latest point known to be in the page tables
	mutable std::atomic<int64_t>  m_va_stats_ns {0};
	mutable uint32_t              m_va_slow    = 0;       // slow or failed ones logged
	struct VaRecent {
		uint64_t point;
		uint32_t op;     // the last op at this point
		uint32_t target; // 2 the dummy, 1 a buffer, 0 none
		uint64_t size;   // all ops at this point
		uint32_t count;  // ops at this point: more than 1 for a GEM_VA2 batch
	};
	mutable std::array<VaRecent, 64> m_va_recent {}; // the last VaOps, for the slow-wait log
	static constexpr uint64_t     kVaProbeAddress = 0x6f0000000000ull; // InitVaTimeline's CLEAR, nothing maps it
	static constexpr uint32_t     kVmExplicitSync = 1u << 10u;         // AMDGPU_VM_EXPLICIT_SYNC (Linux 6.11)
	bool                          m_va_refused    = false;             // InitVaExplicit: the kernel refused the flag (PrtNetUnsync)
	bool                          m_va_explicit   = false;             // InitVaExplicit: unmaps sync explicitly (GEM_VA flag or GEM_VA2)
	bool                          m_va_flag10     = false;             // InitVaExplicit: GEM_VA takes AMDGPU_VM_EXPLICIT_SYNC
	bool                          m_va2           = false;             // InitVa2: REPLACE and MAP go out as GEM_VA2
	mutable std::vector<GemVaMapping> m_va_batch;                       // Va2Batch's queued ops
	mutable int                   m_va_batch_depth = 0;                 // open Va2Batch scopes
	mutable uint64_t              m_va2_ops   = 0;                      // ops and ioctls sent as GEM_VA2
	mutable uint64_t              m_va2_calls = 0;
	int                           m_mem_fd = -1;
	int                           m_kfd_fd  = -1; // KYTY_NATIVE_GPU_KFD_MEMORY: see InitKfd
	uint32_t                      m_kfd_gpu = 0;
	bool                          m_kfd_userptr = false; // KYTY_NATIVE_GPU_KFD_QUEUES: external ranges are KFD userptr buffers
	bool                          m_kfd_memory  = false; // blocks are KFD buffers (InitKfd)
	Bo                            m_tlb_bo;              // FlushKfdTlb's buffer
	mutable std::mutex            m_handles_mutex;       // m_last_handles
	mutable std::vector<uint32_t> m_last_handles;        // CreatedHandles' last list
	mutable std::atomic<bool>     m_flush_owed {false};          // AfterMap left the flush to the next KFD submission
	mutable std::atomic<uint64_t> m_kfd_flushed_changes {0};     // KfdFlushedChanges
	mutable std::atomic<uint64_t> m_handles_gen {1};     // bumped on any resident/carve/external change (CreatedHandles)
	mutable std::atomic<uint64_t> m_listed_handles_gen {0}; // bumped only when CreatedHandles() output set changes
	mutable uint64_t              m_last_handles_gen = 0; // under m_handles_mutex: m_handles_gen of m_last_handles
	mutable std::atomic<uint64_t> m_va_changes {0};      // VaOp calls (FlushKfdTlb)
	std::vector<std::pair<uint64_t, Bo>> m_retired;         // (VaChanges when moved off, buffer): ReleaseRetired
	struct RetiredGrace {
		int64_t deadline_ms;
		Bo      bo;
	};
	std::vector<RetiredGrace>     m_retired_grace;          // (GPU-VA lifetime guard) retired buffers held past their flush
	std::atomic<bool>             m_has_retired {false};    // lock-free check for pending m_retired entries
	std::atomic<bool>             m_kfd_queues_used {false}; // SetKfdQueuesUsed
	mutable uint64_t              m_kfd_va_next = 0x600000000000ull; // private VAs of the KFD allocations
	uint8_t*                      m_alias  = nullptr;
	uint64_t                      m_size   = 0;
	uint64_t                      m_resident_bytes = 0;
	uint64_t                      m_touched_bytes  = 0;
	uint64_t                      m_demoted_blocks = 0;
	std::vector<Block>            m_blocks;
	std::unique_ptr<std::atomic<uint8_t>[]> m_block_resident;
	size_t                        m_block_resident_count = 0;
	std::map<uint64_t, View>      m_views;     // guest VA -> view of the backing
	// (superkeka 1091faa3) For each 16 MiB block of the backing, the guest VAs of the views that map some of its bytes
	// (IndexViewUnlocked), so promoting, demoting or carving a block visits its own views, not all of them: a title maps
	// tens of thousands of views.
	std::vector<std::vector<uint64_t>> m_block_views;
	std::map<uint64_t, uint64_t>  m_coherent;  // backing ranges of coherent memory types: start -> end
	std::map<uint64_t, uint64_t>  m_garlic;    // backing ranges of GPU-only types (KYTY_NATIVE_GPU_GARLIC): start -> end
	std::atomic<uint64_t>         m_garlic_blocks {0};
	mutable GpuMappingIndex       m_mapping_index; // read-only queries never acquire m_lock
	// KYTY_GEM_DMABUF_CACHE: DmabufPieces' last answers by backing range, valid while m_dmabuf_gen is theirs.
	struct DmabufKnown {
		uint64_t                 start; // in the backing
		uint64_t                 size;
		uint64_t                 gen;
		std::vector<DmabufPiece> pieces;
	};
	static constexpr size_t          kDmabufKnownMax = 16;
	mutable std::mutex               m_dmabuf_known_mutex; // after m_lock; short, never across a GPU operation
	mutable std::vector<DmabufKnown> m_dmabuf_known;
	mutable std::atomic<uint64_t>    m_dmabuf_gen {0};     // a dma-buf closed or a carve made
	// KYTY_GEM_PENDING_INDEX: binds whose page-table update is still waited for (PendingFinishUnlocked); under m_lock.
	mutable PendingMap            m_pending_direct;
	mutable PendingMap            m_pending_external;
	mutable bool                  m_has_pending = false;
	std::vector<Bo>               m_own;     // BindOwnBuffer's buffers, kept for the process's life
	Bo                            m_dummy;     // GPU target of every non-resident block
	uint8_t*                      m_dummy_cpu = nullptr;
	static inline std::atomic<uint32_t> s_promoting {0}; // blocks being moved right now
	static inline std::atomic<uint32_t> s_mover_wants {0};    // moves waiting for direct writers, or running
	static inline std::atomic<uint32_t> s_direct_writers {0}; // DirectWriteEnter without its Leave yet
	std::thread                   m_mover;      // runs MoveBlock (see there)
	std::mutex                    m_mover_lock;
	std::condition_variable       m_mover_cv;
	MoveJob*                      m_mover_job  = nullptr;
	bool                          m_mover_stop = false;
	std::map<uint64_t, External>  m_external; // guest VA -> userptr buffer for non-direct ranges
	std::array<std::pair<uint64_t, uint64_t>, 3> m_prt {}; // PRT apertures (start, size), SetPrtAperture
	std::array<std::pair<uint64_t, uint64_t>, 2> m_net {}; // PRT net windows (start, size), size 0 = none (InstallPrtNet)
	static constexpr uint64_t     kNetBottom = 0x10000ull; // AMDGPU_VA_RESERVED_BOTTOM: GEM_VA refuses VA below
	mutable std::atomic<uint64_t> m_net_presplits {0};     // PreSplitNetUnlocked's PRT pre-splits
	mutable std::atomic<uint64_t> m_net_presplits_skipped {0};                    // KYTY_NATIVE_GPU_PRESPLIT_EXACT: left out
	mutable std::atomic<uint64_t> m_presplit_win_done {0}, m_presplit_win_skipped {0}; // the same, per ReportVaStats window
	mutable bool m_presplit_wait_pending = false; // under m_lock
	mutable std::atomic<uint64_t> m_presplit_kernel {0}; // cuts left to amdgpu V3 (KernelPrtRemainder)
	mutable std::map<uint64_t, uint64_t> m_prt_pieces; // KYTY_NATIVE_GPU_PRESPLIT_EXACT: the kernel's PRT mappings, start -> end
	mutable std::atomic<uint64_t> m_net_unmaps {0};        // unmaps that left PRT inside the net
	std::vector<VaTraceOp>*       m_va_trace = nullptr;    // TraceVaOps
	std::atomic<bool>             m_map_overflow {false}; // a block with GPU access stayed out of map-time residency
	std::atomic<bool>             m_alloc_failed {false}; // PromoteBackingAtAlloc ran out of RAM: not the PS5 mode
	std::map<uint64_t, Carve>     m_carves;             // backing start -> display buffer carve; disjoint (CarveGuestRange)
	uint64_t                      m_carved_bytes = 0;   // their sizes summed (CarveBudget), VRAM carves
	uint64_t                      m_carved_gtt_bytes = 0; // the same for GTT carves (KYTY_PRESENT_IMPORT_GTT), same cap
	mutable TimedMutex            m_lock;     // guards blocks, views, m_external, the carves and the dummy (build L: timed)
	// KYTY_AMM_WINMAP (EnableWindows): the windows, null when off. Their GPU queues are under m_lock; their CPU queues
	// and piece tables under m_win_cpu_lock, taken after m_lock and by the fault handler (WinFaultRetry).
	// KYTY_DMEM_WINMAP adds windows to the same object later (AddDmemWindows), so the pointer is published with release
	// when the object gets its first window, and read with acquire (Win()) by the lock-free paths.
	std::atomic<WinMap::Windows*>        m_win {nullptr};
	WinMap::Windows*                     m_win_own      = nullptr; // the object, created at the first range (m_win_add_lock)
	mutable std::mutex                   m_win_add_lock;         // serialises adding windows (EnableWindows, AddDmemWindows)
	mutable std::array<std::atomic<uint64_t>, 3> m_win_views {}; // MapView: in CPU-side windows, in windows without, outside
	bool                                 m_win_amm            = false; // EnableWindows opened the AMM windows (m_win_add_lock)
	bool                                 m_dmem_win_told_off  = false; // "[dmem-winmap] off" logged (m_win_add_lock)
	uint32_t                             m_dmem_win_opened    = 0;     // KYTY_DMEM_WINMAP windows opened (m_win_add_lock)
	uint32_t                             m_dmem_win_budget_out = 0;    // ranges that found the budget used up (m_win_add_lock)
	mutable bool                         m_win_gpu_off  = false; // a GPU batch was refused: updates go to GEM_VA (m_lock)
	mutable std::atomic<uint64_t>        m_win_gpu_queued {0};   // GPU ops waiting in the window queues
	mutable std::atomic<bool>            m_win_stale_pending {false}; // MarkVaStale while GPU ops waited
	mutable std::mutex                   m_win_cpu_lock;
	mutable std::atomic<int>             m_win_cpu_owner {0};    // thread id holding m_win_cpu_lock, 0 if none
	mutable std::atomic<int>             m_win_ejecting {0};     // a window is giving its CPU side up
	mutable std::mutex                   m_av_lock;
	mutable std::unordered_set<uint32_t> m_av_handles;           // always-valid buffers (with KYTY_AMM_WINMAP only)
	mutable int64_t                      m_win_report_at = 0;    // next "[amm-winmap]" line (m_lock)
	mutable std::array<uint64_t, 5>      m_win_last {};          // counters at the last line
};

} // namespace Libs::Graphics::NativeGpu

#endif // KYTY_GEM_BACKING_SUPPORTED

#endif // EMULATOR_SRC_GRAPHICS_NATIVE_GPU_GEMBACKING_H_
