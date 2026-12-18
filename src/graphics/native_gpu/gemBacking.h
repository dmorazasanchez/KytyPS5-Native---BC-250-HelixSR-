#ifndef EMULATOR_SRC_GRAPHICS_NATIVE_GPU_GEMBACKING_H_
#define EMULATOR_SRC_GRAPHICS_NATIVE_GPU_GEMBACKING_H_

#include "common/debugCounters.h"
#include "common/quietPlay.h"
#include <cstdint>
#if defined(__linux__) && !defined(__APPLE__)
#include <sys/resource.h>
#include <sys/syscall.h>
#endif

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

#include "graphics/native_gpu/hostCallTimes.h"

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
#include <utility>
#include <vector>

#include <fcntl.h>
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

namespace Libs::Graphics::NativeGpu {

// Host mapping calls, timed for KYTY_AMM_STATS (HostCallTimes).
template <typename... A>
inline void* TimedMmap(A... a) {
	const HostCallTimer timer {HostCallTimes::Mmap};
	return ::mmap(a...);
}
template <typename... A>
inline void* TimedMremap(A... a) {
	const HostCallTimer timer {HostCallTimes::Mremap};
	return ::mremap(a...);
}
template <typename... A>
inline int TimedMunmap(A... a) {
	const HostCallTimer timer {HostCallTimes::Munmap};
	return ::munmap(a...);
}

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

// Backs guest direct memory so every guest direct-memory mapping is also mapped into the GPU VM
// at the same virtual address, on /dev/dri/renderD128, while only the memory the GPU actually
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
// The auto mode requests process-owned kernel alignment with the existing shader fallback.
inline bool KernelDwordAlignmentWanted() {
	const char* mode = std::getenv("KYTY_NATIVE_GPU_ATOMIC_ALIGN");
	return mode != nullptr && std::strcmp(mode, "auto") == 0;
}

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

// U1: one bind of a BindBatch (GemBacking::BeginBindBatch/EndBindBatch).
struct GemBindBatchItem {
	uint64_t vaddr  = 0;
	uint64_t size   = 0;
	uint64_t offset = 0;
	uint64_t gen    = 0;
	bool     stale  = false; // over PRT or over a GPU-mapped view: MarkVaStale after landing, as BindViewResult does
};
struct GemBindBatchState {
	bool                          active = false;
	uint64_t                      point  = 0;
	bool                          held_unmap = false;
	std::vector<GemBindBatchItem> items;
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

	// Batch page-table update waits across multi-op mapping batches (KYTY_AMM_VA_BATCH, default ON).
	static bool VaBatchSyncWanted() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_AMM_VA_BATCH");
			return v == nullptr || v[0] != '0';
		}();
		return on;
	}

	// Defers end-of-call WaitVaUpdates() inside VaSync::~VaSync() on the current thread until the
	// outermost DeferVaSync scope ends, coalescing many individual AMM/batch page-table waits into
	// a single DRM timeline syncobj wait at the highest timeline point recorded by the batch.
	class DeferVaSync {
	public:
		explicit DeferVaSync(const GemBacking* g): m_gem(VaBatchSyncWanted() ? g : nullptr) {
			if (m_gem != nullptr) {
				auto& s = DeferredVa();
				if (s.depth == 0) {
					s.gem   = m_gem;
					s.point = 0;
				s.stale = false;
					s.depth = 1;
					m_owner = true;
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
				const bool     stale = s.stale;
				s.depth              = 0;
				s.point              = 0;
				s.stale              = false;
				s.gem                = nullptr;
				m_owner              = false;
				// Fail closed like a single mapping call (VaSync): the batch's views must be in the page tables before
				// the guest sees the calls succeed.
				if (point != 0 && !m_gem->WaitVaUpdates(2000, point)) {
					MappingPublicationFailed("batched VA completion (KYTY_AMM_VA_BATCH)");
				}
				if (stale) {
					m_gem->MarkVaStale();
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
		std::unique_lock<std::mutex> lock(m_lock);
		VaSync                      va_sync(*this, lock);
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
		std::unique_lock<std::mutex> lock(m_lock);
		VaSync                      va_sync(*this, lock);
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
		std::unique_lock<std::mutex> lock(m_lock);
		VaSync                      va_sync(*this, lock);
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
	// KYTY_NATIVE_GPU_PRT_NET_UNSYNC=1: install the net without explicit sync. A correctness win (unmapped reads return
	// zeros instead of faulting, which halts the wave and the ring on this board) at a binding-cost price.
	static bool PrtNetUnsyncWanted() {
		static const char* v = std::getenv("KYTY_NATIVE_GPU_PRT_NET_UNSYNC");
		return v != nullptr && v[0] == '1';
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
	static GemBacking* Create(uint64_t size, const char* device = "/dev/dri/renderD128") {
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
		const char* defer = std::getenv("KYTY_NATIVE_GPU_VA_DEFER");
		const bool requested = defer != nullptr && std::strcmp(defer, "1") == 0;
		self->m_va_defer = requested && self->m_va_flag10 && self->m_va_syncobj != 0;
		std::fprintf(stderr, "GemBacking: VA_DEFER requested=%d effective=%d explicit=%d timeline=%d GEM_VA2=%d presplit_exact=%d\n",
		             requested ? 1 : 0, self->m_va_defer ? 1 : 0, self->m_va_explicit ? 1 : 0, self->m_va_syncobj != 0 ? 1 : 0,
		             self->m_va2 ? 1 : 0, PresplitExactWanted() ? 1 : 0);
		self->m_mem_fd = ::memfd_create("KytyDirectMemoryGem", MFD_CLOEXEC);
		if (self->m_mem_fd < 0 || ::ftruncate(self->m_mem_fd, static_cast<off_t>(size)) != 0) {
			std::fprintf(stderr, "GemBacking: memfd setup failed: %s\n", std::strerror(errno));
			delete self;
			return nullptr;
		}
		void* alias = TimedMmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, self->m_mem_fd, 0);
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
			                ? TimedMmap(nullptr, BlockSize(), PROT_READ | PROT_WRITE, MAP_SHARED, self->m_dummy.dmabuf_fd, 0)
			                : TimedMmap(nullptr, BlockSize(), PROT_READ | PROT_WRITE, MAP_SHARED, self->m_drm_fd,
			                         static_cast<off_t>(self->m_dummy.mmap_offset));
		}
		if (dummy_cpu == MAP_FAILED) {
			std::fprintf(stderr, "GemBacking: dummy buffer setup failed\n");
			delete self;
			return nullptr;
		}
		self->m_dummy_cpu = static_cast<uint8_t*>(dummy_cpu);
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
	// Forced off, with a log line, without explicit sync (each REPLACE over PRT would then wait for every CS job of the
	// VM) and with KFD userptr external ranges (KFD maps them with MAP, which fails over a mapping).
	// Known limits: [0, 64 KiB) cannot be covered (GEM_VA refuses VA below AMDGPU_VA_RESERVED_BOTTOM), so a null
	// pointer still faults there; addresses at or above 1 TiB outside the extended window (garbage or tagged pointers,
	// bits 47:40) are not covered: Kyty's own buffers and KFD's allocations live there, mapped with MAP, and a tagged
	// function pointer that read zeros would run zeros, a hang without a fault.
	bool InstallPrtNet(const std::array<std::pair<uint64_t, uint64_t>, 2>& windows, int mode = PrtNetMode()) {
		if (mode <= 0) {
			return false;
		}
		const char* name = mode >= 2 ? "all" : "ps5";
		std::lock_guard<std::mutex> lock(m_lock);
		const bool unsync = PrtNetUnsyncWanted() && !m_kfd_userptr;
		if ((!m_va_explicit && !unsync) || m_kfd_userptr) {
			if (!m_va_explicit) {
				const char* v = std::getenv("KYTY_NATIVE_GPU_VA_EXPLICIT");
				std::fprintf(stderr, "GemBacking: no PRT net (KYTY_NATIVE_GPU_PRT_NET=%s): page-table updates sync implicitly: %s\n",
				             name,
				             v != nullptr && v[0] == '0' ? "KYTY_NATIVE_GPU_VA_EXPLICIT=0"
				             : !AlwaysValidWanted()       ? "blocks are not always valid (KYTY_NATIVE_GPU_ALWAYS_VALID=0 or map "
				                                            "residency off)"
				                                          : "this kernel rejected AMDGPU_VM_EXPLICIT_SYNC");
			}
			if (m_kfd_userptr) {
				std::fprintf(stderr, "GemBacking: no PRT net (KYTY_NATIVE_GPU_PRT_NET=%s): external ranges are KFD userptr buffers "
				                     "(KYTY_NATIVE_GPU_KFD_USERPTR=0: render-node userptr), and MAP fails over PRT\n",
				             name);
			}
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
		if (!m_va_explicit) {
			std::fprintf(stderr, "GemBacking: PRT net installed without explicit sync (KYTY_NATIVE_GPU_PRT_NET_UNSYNC=1); "
			                     "every bind over PRT now waits for every submission, unmapped reads no longer fault\n");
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
		if (m_va2) {
			std::fprintf(stderr, "GemBacking: GEM_VA2: %llu ops in %llu ioctls, %llu refused batches re-sent as GEM_VA\n",
			             static_cast<unsigned long long>(m_va2_ops), static_cast<unsigned long long>(m_va2_calls),
			             static_cast<unsigned long long>(m_va2_replays));
		}
		if (PrtNetOnUnlocked()) {
			std::fprintf(stderr, "GemBacking: PRT net: %llu pre-splits, %llu unmaps left PRT\n",
			             static_cast<unsigned long long>(m_net_presplits.load(std::memory_order_relaxed)),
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
		if (m_win_own) {
			m_win.store(nullptr, std::memory_order_release);
			m_win_own->Close();
			m_win_own.reset();
		}
		for (const auto& [vaddr, ext]: m_external) {
			CloseExternal(vaddr, ext);
		}
		if (m_alias != nullptr) {
			TimedMunmap(m_alias, m_size);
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
			TimedMunmap(m_dummy_cpu, BlockSize());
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
		std::lock_guard<std::mutex> lock(m_lock);
		m_mapping_index.Erase(GpuMappingIndex::Kind::Direct, vaddr, vaddr + size);
		// Lock order: guest state -> GEM -> window CPU. Transient protection
		// takes only the CPU lock under shared state, never the GEM lock.
		const auto* windows = Win();
		const bool win = windows != nullptr && windows->CpuTouches(vaddr, size);
		std::unique_lock cpu(m_win_cpu_lock, std::defer_lock);
		if (windows != nullptr) {
			WinReportUnlocked();
			m_win_views[win ? 0 : (windows->Overlaps(vaddr, size) ? 1 : 2)].fetch_add(1, std::memory_order_relaxed);
			if (win) {
				cpu.lock();
			}
		}
		uint64_t mapped_bytes = 0;
		bool ok = ForEachBackingPiece(offset, size,
		                              [&](const Bo& bo, uint64_t bo_size, uint64_t inner, bool resident, bool carved, uint64_t done, uint64_t part) {
			if (win) {
				return WinCpuMapPieceUnlocked(bo, bo_size, inner, resident, carved, vaddr + done, part, offset + done, prot);
			}
			void* const dst = reinterpret_cast<void*>(vaddr + done);
			const bool  mapped =
			    resident ? MapBoPiece(bo, bo_size, inner, part, prot, dst)
			             : TimedMmap(dst, part, prot, MAP_SHARED | MAP_FIXED, m_mem_fd, static_cast<off_t>(offset + done)) == dst;
			if (!mapped) {
				std::fprintf(stderr, "GemBacking: view mmap at 0x%llx (+0x%llx, %s %llu) failed: %s\n",
				             static_cast<unsigned long long>(vaddr + done), static_cast<unsigned long long>(part),
				             carved ? "carve of display buffer bytes at" : "block",
				             static_cast<unsigned long long>(carved ? offset + done - inner : (offset + done) / BlockSize()), std::strerror(errno));
				return false;
			}
			mapped_bytes = done + part;
			return true;
		});
		if (win) {
			if (ok) {
				WinFlushCpuLocked();
			} else {
				// A piece can straddle a window, an ordinary VMA and another window.
				// Restore even the failing subpiece: MAP_FIXED may have removed it.
				bool replacing = false;
				ForEachViewOverlap(vaddr, size, [&](auto...) { replacing = true; });
				for (uint32_t i = 0; i < windows->Count(); ++i) {
					Win()->At(i).cpu_ops.clear();
				}
				if (replacing || WinCpuUnmapLocked(vaddr, size) < 0) {
					MappingPublicationFailed("WinMap CPU replacement or rollback");
				}
			}
		}
		if (ok) {
			// A fixed CPU remap drops the old view before BindViewResult can
			// classify its cached GPU translation. Carry that fact into the bind.
			const bool replaced = EraseViewsUnlocked(vaddr, size);
			SetViewUnlocked(vaddr, View {size, offset, false, replaced && windows != nullptr && windows->Overlaps(vaddr, size)});
			m_mapping_index.Replace(GpuMappingIndex::Kind::Direct, {vaddr, vaddr + size, false, 0, offset});
		} else if (mapped_bytes > 0) {
			// Restore placeholder over partially-mapped prefix so callers never inherit leaked VMAs.
			::mmap(reinterpret_cast<void*>(vaddr), mapped_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		}
		return ok;
	}

	// Etisare 0e908838 / 3d33a577. Opt in independently: 1 CPU+GPU, 2 GPU only.
	// Keep the checked publication protocol: CPU batches finish inside the mapping call,
	// GPU batches use VaBatch and its existing VaSync, DeferVaSync and U1 boundaries.
	static int WinMapMode() {
		static const int mode = WinMap::Mode(std::getenv("KYTY_AMM_WINMAP"));
		return mode;
	}
	static int DmemWinMapMode() {
		static const int mode = WinMap::Mode(std::getenv("KYTY_DMEM_WINMAP"));
		return mode;
	}
	static bool WinBatching() {
		static const bool batch = [] {
			const char* v = std::getenv("KYTY_AMM_WINMAP_BATCH");
			return v == nullptr || std::strcmp(v, "0") != 0;
		}();
		return batch;
	}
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
		std::lock_guard<std::mutex> add(m_lock);
		if (Win() != nullptr) {
			return false;
		}
		if (!AlwaysValidWanted() || m_kfd_memory || m_va_syncobj == 0) {
			std::fprintf(stderr, "[amm-winmap] off: requires always-valid GTT and VA timeline fences; "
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
		             static_cast<unsigned long long>(q.max_pinned >> 20u), WinBatching() ? "per mapping call" : "one per update",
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
		if (DmemWinMapMode() == 0 || size == 0 || size > UINT64_MAX - base) {
			return 0;
		}
		std::lock_guard<std::mutex> add(m_lock);
		if (!AlwaysValidWanted() || m_kfd_memory || m_va_syncobj == 0) {
			if (!m_dmem_win_told_off) {
				m_dmem_win_told_off = true;
				std::fprintf(stderr, "[dmem-winmap] off: requires always-valid GTT and VA timeline fences; "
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

	// UnmapRun's CPU side: 0 when [vaddr, vaddr + size) touches no window with its CPU side (the caller maps its
	// placeholder as before), 1 done (window parts queued, other parts given their placeholder), -1 a placeholder failed.
	int WinCpuUnmap(uint64_t vaddr, uint64_t size) const {
		if (Win() == nullptr || !Win()->CpuTouches(vaddr, size)) {
			return 0;
		}
		std::lock_guard cpu(m_win_cpu_lock);
		return WinCpuUnmapLocked(vaddr, size);
	}

private:
	int WinCpuUnmapLocked(uint64_t vaddr, uint64_t size) const {
		bool ok = true;
		Win()->Split(vaddr, size, [&](int i, uint64_t va, uint64_t len, uint64_t) {
			if (i >= 0 && Win()->At(static_cast<uint32_t>(i)).cpu.load(std::memory_order_acquire)) {
				Win()->At(static_cast<uint32_t>(i)).pieces.Erase(va, len);
				WinCpuEnqueueLocked(static_cast<uint32_t>(i), {va, len, 0, 0, WinMap::Uapi::kUnmap, WinMap::Uapi::kSkipGpu, 0});
				return;
			}
			void* const at = reinterpret_cast<void*>(va);
			ok = ::mmap(at, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == at && ok;
		});
		WinFlushCpuLocked();
		return ok ? 1 : -1;
	}

public:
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
		std::lock_guard cpu(m_win_cpu_lock);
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
						// A full, refused batch ejects and restores the entire updated table.
						if (!w.cpu.load(std::memory_order_relaxed)) {
							break;
						}
						WinCpuEnqueueLocked(static_cast<uint32_t>(i), op);
					}
					return;
				}
				WinEjectCpuLocked(static_cast<uint32_t>(i), WinMap::kEjectExec);
			}
			ok = ::mprotect(reinterpret_cast<void*>(va), len, prot) == 0 && ok;
		});
		WinFlushCpuLocked();
		return ok ? 1 : -1;
	}

	// A private (anonymous) commit is about to go into [vaddr, vaddr + size): each window there gives its CPU side up.
	void WinEjectRange(uint64_t vaddr, uint64_t size, uint32_t reason) const {
		if (Win() == nullptr || !Win()->CpuTouches(vaddr, size)) {
			return;
		}
		std::lock_guard cpu(m_win_cpu_lock);
		Win()->Split(vaddr, size, [&](int i, uint64_t, uint64_t, uint64_t) {
			if (i >= 0) {
				WinEjectCpuLocked(static_cast<uint32_t>(i), reason);
			}
		});
	}

	// The fault handler never acquires the CPU or GEM lock, allocates, or submits ioctls.
	// A fault can arrive just after the placeholder has been repopulated. Retry once.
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

	// m_lock serializes additions and GPU batches. Publish only after a successful
	// CREATE, and keep the object alive until guest teardown, before closing DRM.
	WinMap::Windows* WinObjectAddLocked() {
		if (!m_win_own) {
			m_win_own = std::make_unique<WinMap::Windows>([fd = m_drm_fd](unsigned long request, void* arg) {
				// Submit handles partial progress on EINTR. Do not retry the whole ioctl here.
				return ::ioctl(fd, request, arg) == -1 ? -errno : 0;
			});
		}
		return m_win_own.get();
	}
	void WinPublishAddLocked() {
		if (m_win_own->Count() != 0) {
			m_win.store(m_win_own.get(), std::memory_order_release);
		}
	}

	// Called with the GEM lock held. CPU-only counters can change concurrently.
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

	void WinNote(uint32_t reason, const char* detail) const {
		Win()->stats.reasons[reason].fetch_add(1, std::memory_order_relaxed);
		static std::array<std::atomic<bool>, WinMap::kReasonCount> told {};
		if (!told[reason].exchange(true)) {
			std::fprintf(stderr, "[amm-winmap] first fallback, %s: %s\n", WinMap::ReasonName(reason), detail);
		}
	}

	// m_win_cpu_lock held.
	void WinCpuEnqueueLocked(uint32_t i, const WinMap::Uapi::Op& op) const {
		auto& w = Win()->At(i);
		w.cpu_ops.push_back(op);
		if (!WinBatching() || w.cpu_ops.size() >= Win()->MaxOps()) {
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
		void* const at = reinterpret_cast<void*>(w.va);
		if (::mmap(at, w.size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != at) {
			std::fprintf(stderr, "[amm-winmap] window %u: the placeholder over it failed: %s\n", w.id, std::strerror(errno));
			std::abort();
		}
		uint64_t pieces = 0;
		w.pieces.ForEachAll([&](uint64_t start, const WinMap::Piece& p) {
			// Even a PROT_NONE piece must remain file-backed for a later mprotect.
			Bo bo;
			bo.handle       = p.handle;
			bo.mmap_offset  = p.mmap_offset;
			bo.always_valid = true;
			pieces++;
			if (!MapBoPiece(bo, p.bo_size, p.inner, p.end - start, WinMap::HostProt(p.prot), reinterpret_cast<void*>(start))) {
				MappingPublicationFailed("WinMap CPU view restoration");
			}
		});
		w.pieces.Clear();
		w.cpu.store(false, std::memory_order_release);
		w.ejected.fetch_add(1, std::memory_order_release);
		m_win_ejecting.fetch_sub(1, std::memory_order_seq_cst);
		struct timespec t1 {};
		clock_gettime(CLOCK_MONOTONIC, &t1);
		const double ms = static_cast<double>((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec)) / 1e6;
		WinNote(reason, detail);
		std::fprintf(stderr, "[amm-winmap] window %u (0x%llx +0x%llx): CPU side given up (%s): %llu piece(s) mapped again with mmap, "
		             "in %.1f ms (faulting threads waited); its GPU side stays batched\n",
		             w.id, static_cast<unsigned long long>(w.va), static_cast<unsigned long long>(w.size), WinMap::ReasonName(reason),
		             static_cast<unsigned long long>(pieces), ms);
	}

	// m_lock held: a buffer under backing [offset, offset + size) is about to change (promotion of a resident block,
	// export, demotion, carve): queued GPU ops go out while their handles are open, and each window with a CPU piece of
	// those bytes gives its CPU side up (the window cannot map the new buffer when it is not always valid, and its pieces
	// name the old one).
	void WinSettleBackingUnlocked(uint64_t offset, uint64_t size) const {
		if (Win() == nullptr) {
			return;
		}
		if (!m_va_batch.empty()) {
			if (FlushVaBatch() != 0) {
				MappingPublicationFailed("VA batch before WinMap backing change");
			}
			MarkVaStale();
		}
		std::lock_guard cpu(m_win_cpu_lock);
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
		Win()->Split(dst, part, [&](int i, uint64_t va, uint64_t len, uint64_t delta) {
			if (!ok) {
				return;
			}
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
			ok = mapped;
		});
		return ok;
	}

public:
	// Maps backing bytes [offset, offset + size) into this device's GPU VM at `vaddr`, the same
	// address the CPU view uses, so guest pointers are valid on the GPU unchanged: resident blocks
	// map their buffer, the others the dummy, a display buffer's bytes their carve (plain page flags, as
	// CarveGuestRange maps them). REPLACE drops whatever was mapped there before. All guest memory is
	// mapped readable, writable and executable (shaders live in guest memory).
	// Batched (U1, KYTY_AMM_U1=1): the bind's GEM_VAs went out but their fence is awaited by EndBindBatch(), which the
	// AMM engine calls before anything can observe the map (the next non-map command, the submit's completion, the
	// QueueOrder release of APR reads). Only the thread that called BeginBindBatch() gets it.
	enum class BindState { Rejected, Pending, Ready, Indeterminate, LegacyImplicit, Batched };
	struct BindResult {
		BindState state    = BindState::Rejected;
		uint64_t  point    = 0;
		// Pending is publishable only under the established deferred submission protocol (VA_DEFER=1).
		bool      deferred = false;
		[[nodiscard]] bool Publishable() const {
			return state == BindState::Ready || state == BindState::LegacyImplicit || state == BindState::Batched ||
			       (state == BindState::Pending && deferred);
		}
	};

	// U1: binds of the calling thread between BeginBindBatch() and EndBindBatch() skip their own page-table wait.
	// EndBindBatch() waits once for the last of their timeline points (the SDMA runs page-table jobs in order, so that
	// covers all of them), then publishes each view that is still the one bound (same generation), as BindViewResult
	// does after its own wait. False when the fence did not land: the views stay unpublished and not GPU-mapped, and
	// the caller must stop as MapView does for an unconfirmed bind. Not used under KYTY_NATIVE_GPU_VA_DEFER=1 (binds
	// do not wait there) or without the VM timeline.
	static void BeginBindBatch() {
		t_bind_batch.active = true;
	}
	[[nodiscard]] static bool BindBatchOpen() { return t_bind_batch.active; }
	bool EndBindBatch() {
		auto& b  = t_bind_batch;
		b.active = false; // before the flush: VaHeld() is false from here on
		const bool held_unmap = std::exchange(b.held_unmap, false);
		const bool selective_flush = KfdFlushOnMapMode() == 3;
		std::vector<BindBatchItem> items;
		items.swap(b.items);
		b.point = 0;
		// U1+GEM_VA2: the ops this thread held (binds and unbinds) go out now, as one GEM_VA2 (or re-sent one GEM_VA
		// each when the kernel refused the batch). Another thread may already have flushed them with its own ops:
		// either way the latest point covers them (the page-table jobs run in order).
		uint64_t point     = 0;
		bool     issued_ok = true;
		{
			std::lock_guard<std::mutex> lock(m_lock);
			if (!m_va_batch.empty()) {
				issued_ok = FlushVaBatch() == 0;
				if (!selective_flush || held_unmap) {
					MarkVaStale(); // held unbinds replaced GPU-mapped ranges
				}
			}
			point = m_va_point;
		}
		if (items.empty() && !held_unmap) {
			return issued_ok;
		}
		bool stale = false;
		for (const auto& i: items) {
			stale = stale || i.stale;
		}
		const bool flush = point != 0 && (selective_flush ? (stale || held_unmap) : (WinActive() && KfdFlushOnMap()));
		const bool landed = issued_ok && ((flush && AfterMap(point, 50u)) || WaitVaUpdates(2000, point));
		std::lock_guard<std::mutex> lock(m_lock);
		if (landed && (stale || (held_unmap && WinActive()))) {
			MarkVaStale();
		}
		for (const auto& i: items) {
			auto       it   = m_views.find(i.vaddr);
			const bool same = it != m_views.end() && it->second.gen == i.gen && it->second.size == i.size && it->second.offset == i.offset;
			if (!same) {
				continue; // rebound or unbound since: that newer operation owns the range's state
			}
			it->second.gpu = landed;
			if (landed) {
				m_mapping_index.Replace(GpuMappingIndex::Kind::Direct, {i.vaddr, i.vaddr + i.size, true, 0, i.offset});
			}
		}
		m_u1_batches.fetch_add(1, std::memory_order_relaxed);
		m_u1_binds.fetch_add(items.size(), std::memory_order_relaxed);
		return landed;
	}
	[[nodiscard]] uint64_t U1Batches() const { return m_u1_batches.load(std::memory_order_relaxed); }
	[[nodiscard]] uint64_t U1Binds() const { return m_u1_binds.load(std::memory_order_relaxed); }
	[[nodiscard]] uint64_t VaWaitCount() const { return m_va_waits.load(std::memory_order_relaxed); }
	bool BindView(uint64_t vaddr, uint64_t size, uint64_t offset) {
		return BindViewResult(vaddr, size, offset).Publishable();
	}
	BindResult BindViewResult(uint64_t vaddr, uint64_t size, uint64_t offset) {
		if (size == 0 || !EnsureRange(offset, size)) {
			return {};
		}
		std::unique_lock<std::mutex> lock(m_lock);
		bool                         replaced_gpu = false;
		{
			auto it = m_views.upper_bound(vaddr);
			if (it != m_views.begin()) {
				--it;
			}
			for (; it != m_views.end() && it->first < vaddr + size; ++it) {
				if ((it->second.gpu || it->second.replaced_gpu) && it->first + it->second.size > vaddr) {
					replaced_gpu = true;
					break;
				}
			}
		}
		m_mapping_index.Erase(GpuMappingIndex::Kind::Direct, vaddr, vaddr + size);
		// PRT bindings also need a completed update or a deferred submission dependency.
		VaSync     va_sync(*this, lock);
		const bool over_prt = PreSplitNetUnlocked(vaddr, size);
		// The pre-split's PRT ops stay their own ioctls (see PreSplitNetUnlocked); the view's pieces go out together.
		VaBatch batch(*this);
		bool    any_carve = false;
		bool    ok        = ForEachBackingPiece(offset, size,
		                                        [&](const Bo& bo, uint64_t, uint64_t inner, bool resident, bool carved, uint64_t done, uint64_t part) {
			if (carved) {
				any_carve = true;
				return VaOp(AMDGPU_VA_OP_REPLACE, bo.handle, vaddr + done, inner, part) == 0;
			}
			return VaReplace(resident ? bo : m_dummy, vaddr + done, inner, offset + done, part) == 0;
		});
		ok            = batch.Flush() == 0 && ok;
		va_sync.defer = ok && !any_carve;
		// Record the GPU-bound view with a unique generation before optionally unlocking for the wait:
		// gpu=true ensures concurrent PromoteBlockUnlocked/CarveGuestRange/RetypeView still update its
		// GPU PTEs while m_mapping_index remains unpublished until the page-table fence lands.
		const uint64_t bind_gen = ++m_view_gen;
		if (ok) {
			auto it = m_views.find(vaddr);
			if (it != m_views.end() && it->second.size == size && it->second.offset == offset) {
				it->second.gpu = true;
				it->second.gen = bind_gen;
				it->second.replaced_gpu = false;
			} else {
				EraseViewsUnlocked(vaddr, size);
				SetViewUnlocked(vaddr, View {size, offset, true, false, bind_gen});
			}
		}
		const uint64_t point    = m_va_point;
		const bool     deferred = ok && va_sync.defer && m_va_defer && point != va_sync.start;
		const uint64_t scoped_point = ok ? va_sync.ScopedPoint() : 0;
		// U1: the wait (and the publication after it) moves to EndBindBatch(). The view is already recorded as
		// GPU-bound with bind_gen, exactly as during the unlocked wait below.
		// With GEM_VA2 the bind's ops may still be queued (held to EndBindBatch): nothing issued yet, point unchanged.
		if (ok && t_bind_batch.active && !m_va_defer && m_va_syncobj != 0 && (point != va_sync.start || !m_va_batch.empty())) {
			va_sync.Cancel();
			t_bind_batch.items.push_back({vaddr, size, offset, bind_gen, over_prt || replaced_gpu});
			t_bind_batch.point = std::max(t_bind_batch.point, point);
			return {BindState::Batched, point, false};
		}
		bool           landed   = false;
		if (ok) {
			// Release m_lock while waiting for the kernel page-table fence so unrelated threads
			// (APR/AMM/submission) do not stall behind GPU SDMA updates.
			// Tell the live flush about this replacement without publishing a generation before its
			// update. The kernel waits for the page table and then invalidates queued VMIDs.
			va_sync.replaces_cached = over_prt || replaced_gpu;
			landed = va_sync.Finish(true);
		} else {
			va_sync.Cancel();
		}
		if (!lock.owns_lock()) {
			lock.lock();
		}
		if (!ok || !landed) {
			// A failed multi-piece operation or timed-out fence must never advertise GPU readiness.
			if (auto it = m_views.find(vaddr); it != m_views.end() && it->second.size == size && it->second.offset == offset) {
				if (!ok || it->second.gen == bind_gen) {
					it->second.gpu = false;
				}
			}
			return {ok ? BindState::Pending : BindState::Indeterminate, point, false};
		}
		// A KFD flush issued before the page-table write can refill from the old mapping. Publish
		// the invalidation after its fence lands or after the pending dependency is recorded.
		if (scoped_point == 0 && (over_prt || replaced_gpu)) {
			MarkVaStale();
		}
		auto it = m_views.find(vaddr);
		if (it != m_views.end() && it->second.gen == bind_gen && it->second.size == size && it->second.offset == offset) {
			it->second.gpu = true;
			// A coalesced wait has the same readiness requirement as a deferred submission.
			m_mapping_index.Replace(GpuMappingIndex::Kind::Direct, {vaddr, vaddr + size, true, deferred ? point : scoped_point, offset});
		}
		if (scoped_point != 0) {
			return {BindState::Batched, scoped_point, false};
		}
		return {deferred ? BindState::Pending : (m_va_syncobj != 0 ? BindState::Ready : BindState::LegacyImplicit), point, deferred};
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
		std::lock_guard<std::mutex> lock(m_lock);
		const uint64_t end      = offset + size;
		const bool     coherent = CoherentType(type);
        if (GarlicWanted()) {
            const bool garlic=type==11 && !coherent;
            if (!garlic && offset<m_size && size<=m_size-offset) {
                for (uint64_t i=offset/BlockSize(); i<=(end-1)/BlockSize(); ++i) {
                    if (m_blocks[i].resident && m_blocks[i].bo.garlic_wc)
                        MappingPublicationFailed("experimental Garlic retype; restart with Garlic disabled");
                }
            }
            SetRange(m_garlic, offset, end, garlic);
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
			if (!Common::QuietPlay()) std::fprintf(stderr, "GemBacking: direct memory 0x%llx +0x%llx (type %d) maps coherent (MTYPE %s)\n",
			             static_cast<unsigned long long>(offset), static_cast<unsigned long long>(size), type,
			             CoherentMtype() == AMDGPU_VM_MTYPE_RW ? "C_RW_S" : "CC");
		}
		return true;
	}

	// mtypeprotect of a mapped view: backing bytes [offset, offset + size) at `vaddr` take `type`, and every
	// GPU-mapped view/alias covering those backing bytes is rebound with the new MTYPE.
	void RetypeView(uint64_t vaddr, uint64_t size, uint64_t offset, int type) {
		(void)vaddr;
		if (size == 0 || !SetMemoryType(offset, size, type)) {
			return;
		}
		struct RebindSlice {
			uint64_t va;
			uint64_t len;
			uint64_t off;
		};
		std::vector<RebindSlice> slices;
		{
			std::lock_guard<std::mutex> lock(m_lock);
			const uint64_t backing_end = offset + size;
			for (const auto& [va, view]: m_views) {
				if (!view.gpu) {
					continue;
				}
				const uint64_t vs = std::max(view.offset, offset);
				const uint64_t ve = std::min(view.offset + view.size, backing_end);
				if (vs < ve) {
					slices.push_back({va + (vs - view.offset), ve - vs, vs});
				}
			}
		}
		if (!slices.empty()) {
			for (const auto& s: slices) {
				if (!BindView(s.va, s.len, s.off)) {
					MappingPublicationFailed("GPU retype alias rebind");
				}
			}
			MarkVaStale(); // KFD queues may hold the old translations
		}
	}

	// Retypes every backed slice currently mapped in [vaddr, vaddr + size) using the actual backing
	// offsets recorded in m_views (required for Pooled ranges whose VirtualRanges::Range::offset is 0).
	void RetypeVirtualRange(uint64_t vaddr, uint64_t size, int type) {
		if (size == 0) {
			return;
		}
		struct BackingSlice {
			uint64_t va;
			uint64_t len;
			uint64_t off;
		};
		std::vector<BackingSlice> backing;
		{
			std::lock_guard<std::mutex> lock(m_lock);
			const uint64_t end = vaddr + size;
			auto           it  = m_views.upper_bound(vaddr);
			if (it != m_views.begin()) {
				--it;
			}
			for (; it != m_views.end() && it->first < end; ++it) {
				const uint64_t vs = std::max(it->first, vaddr);
				const uint64_t ve = std::min(it->first + it->second.size, end);
				if (vs < ve) {
					backing.push_back({vs, ve - vs, it->second.offset + (vs - it->first)});
				}
			}
		}
		for (const auto& s: backing) {
			RetypeView(s.va, s.len, s.off, type);
		}
	}

	// Removes every GPU mapping in [vaddr, vaddr + size) and forgets the views there (the caller has
	// already unmapped the CPU side).
	bool UnbindView(uint64_t vaddr, uint64_t size) {
		if (size == 0) {
			return true;
		}
		std::unique_lock<std::mutex> lock(m_lock);
		const bool selective_flush = KfdFlushOnMapMode() == 3;
		// In a window the unmap also changes cached GPU translations. Modes 1/2
		// must run AfterMap too. Held VA2 ops are flushed at EndBindBatch.
		const bool sync = selective_flush || (WinActive() && Win()->Overlaps(vaddr, size) && KfdFlushOnMap());
		const bool held = sync && VaHeld();
		VaSync va_sync(*this, lock, sync && !held);
		const KeptWindows kept = KeptWindowsUnlocked(vaddr, size);
		EraseViewsUnlocked(vaddr, size);
		RemapKeptUnlocked(vaddr, size, kept);
		// With explicit sync the unmap does not wait for this VM's jobs, so a job still running on the range must not
		// fault (on this board a GPU VM fault halts the wave and the ring with it): the range goes PRT, which reads zeros
		// and drops writes, the way a PRT aperture's holes behave, and the next mapping there replaces it.
		bool ok;
		if (m_va_explicit) {
			ok = VaOp(AMDGPU_VA_OP_REPLACE, 0, vaddr, 0, size, AMDGPU_VM_PAGE_PRT) == 0;
			MarkVaStale();
			if (InPrtNetUnlocked(vaddr, size)) {
				m_net_unmaps.fetch_add(1, std::memory_order_relaxed);
			}
		} else {
			// Without explicit sync the PRT net is off, so this covers the aperture holes only.
			ok = VaOp(AMDGPU_VA_OP_CLEAR, 0, vaddr, 0, size) == 0;
			MarkVaStale();
			MapNetHolesUnlocked(vaddr, size, true);
		}
		if (held && ok) t_bind_batch.held_unmap = true;
		if (!ok) va_sync.Cancel();
		return ok && va_sync.Finish(true);
	}

	// The 2 MiB windows around the ends of a range about to be unmapped, when one GPU-mapped view covers the whole window:
	// amdgpu may then hold its mapping as one 2 MiB entry. Cutting into such an entry makes the kernel build a page table
	// of zeros, write only the cut range and switch to that table at the end of the ioctl; the part of the old mapping
	// kept around the cut waits for its buffer's next update (the next CS ioctl), and a job still running on it faults
	// Partial unmap of a 2 MiB window whose mapping covers the whole window: amdgpu may hold it as one huge PDE.
	// On kernels without patch 0040/0039 (amdgpu.bc250_prt_remainder_huge=Y), including kernels with only 0033
	// (bc250_prt_remainder=Y), unbinding the tail to PRT leaves the kept head unmapped until its next update and
	// causes a GPU page fault (MastaG 83ea9ef). With patch 0040/0039 (bc250_prt_remainder_huge=Y), amdgpu rewrites
	// the kept part itself in the same GEM_VA (MastaG 0a77a67).
	// KYTY_NATIVE_GPU_KEPT_REMAP: 1 force on, 0 force off, unset: on unless bc250_prt_remainder_huge=Y.
	struct KeptWindows {
		bool head = false; // the window holding vaddr, when vaddr is not 2 MiB aligned
		bool tail = false; // the window holding vaddr + size, when that is not 2 MiB aligned
	};
	static constexpr uint64_t kHugeEntry = 2ull << 20u;
	static bool KeptRemap() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_KEPT_REMAP");
			if (v != nullptr && v[0] == '1') {
				std::fprintf(stderr, "GemBacking: kept part of a split 2 MiB entry: remapped by Kyty (KYTY_NATIVE_GPU_KEPT_REMAP=1)\n");
				return true;
			}
			if (v != nullptr && v[0] == '0') {
				std::fprintf(stderr, "GemBacking: kept part of a split 2 MiB entry: remap off (KYTY_NATIVE_GPU_KEPT_REMAP=0)\n");
				return false;
			}
			return !KernelKeepsHugeRemainder();
		}();
		return on;
	}
	KeptWindows KeptWindowsUnlocked(uint64_t vaddr, uint64_t size) const {
		KeptWindows   k;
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
		VaBatch    batch(*this);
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
				const bool repaired = ForEachBackingPiece(offset, ve - vs, [&](const Bo& bo, uint64_t, uint64_t inner, bool resident, bool carved, uint64_t done, uint64_t part) {
					if (carved) {
						return VaOp(AMDGPU_VA_OP_REPLACE, bo.handle, vs + done, inner, part) == 0;
					}
					return VaReplace(resident ? bo : m_dummy, vs + done, inner, offset + done, part) == 0;
				});
				if (!repaired) {
					MappingPublicationFailed("kept-window alias repair");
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
		if (batch.Flush() != 0) {
			MappingPublicationFailed("kept-window alias repair batch");
		}
	}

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
		std::lock_guard<std::mutex> lock(m_lock);
		return InPrtNetUnlocked(vaddr, size);
	}
	[[nodiscard]] bool PrtNetOn() const {
		std::lock_guard<std::mutex> lock(m_lock);
		return PrtNetOnUnlocked();
	}
	// Binds into a net hole that got a PRT pre-split, and unmaps that left PRT in the net, so far.
	[[nodiscard]] uint64_t NetPresplits() const { return m_net_presplits.load(std::memory_order_relaxed); }
	[[nodiscard]] uint64_t NetUnmaps() const { return m_net_unmaps.load(std::memory_order_relaxed); }
	// Kept parts mapped again around partial unmaps of 2 MiB windows (RemapKeptUnlocked), so far.
	[[nodiscard]] uint64_t KeptRemaps() const { return m_kept_remaps.load(std::memory_order_relaxed); }

	// For tests: every GEM_VA this backing issues from now on is appended to *trace (nullptr stops it).
	struct VaTraceOp {
		uint32_t op;
		uint32_t handle;
		uint64_t vaddr;
		uint64_t size;
		uint32_t flags; // page flags, without the explicit-sync flag
	};
	void TraceVaOps(std::vector<VaTraceOp>* trace) {
		std::lock_guard<std::mutex> lock(m_lock);
		m_va_trace = trace;
	}
	// sceKernelSetPrtAperture (index 0-2): on PS5 the GPU reads zeros from, and drops writes to, the
	// pages of a PRT aperture that nothing is mapped at. Titles map sparse resources into one piece by
	// piece and clear them whole (My First Gran Turismo's track load), which here faulted and hung the
	// gfx ring. The holes get PRT mappings, which behave the same; guest mappings replace them
	// (REPLACE), and unbinding one gives the hole back. Inside the PRT net the holes are PRT with or
	// without an aperture: an aperture's removal leaves them so, and a new one there has nothing to map.
	void SetPrtAperture(int index, uint64_t vaddr, uint64_t size) {
		if (index < 0 || static_cast<size_t>(index) >= m_prt.size()) {
			return;
		}
		std::unique_lock<std::mutex> lock(m_lock);
		VaSync                      va_sync(*this, lock);
		const auto old = m_prt[static_cast<size_t>(index)];
		m_prt[static_cast<size_t>(index)] = {vaddr, size};
		if (old.second != 0) {
			va_sync.replaces_cached = true;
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
		std::unique_lock<std::mutex> lock(m_lock);
		VaSync                      va_sync(*this, lock);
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
private:
	struct CachedPieces {
		uint64_t backing, size;
		std::vector<DmabufPiece> pieces;
	};
	mutable std::mutex m_piece_lock;
	mutable std::vector<CachedPieces> m_known;

	static bool CachePieces() {
		static const bool on = [] {
			const auto* v = std::getenv("KYTY_NATIVE_GPU_PIECE_CACHE");
			return v && std::strcmp(v, "1") == 0;
		}();
		return on;
	}

	// m_lock held. Drop borrowed fds BEFORE changing residency or moving
	// any alias. No miss can refill until the entire transition finishes.
	void InvalidatePiecesUnlocked() {
		if (!CachePieces()) return;
		std::lock_guard guard(m_piece_lock);
		m_known.clear();
	}

public:
	bool DmabufPieces(uint64_t vaddr, uint64_t size, std::vector<DmabufPiece>& out) const {
		if (CachePieces() && size) {
			std::lock_guard guard(m_piece_lock);
			GpuMappingIndex::Range r {};
			if (m_mapping_index.TryLookupDirect(vaddr, &r) && size <= r.end - vaddr) {
				const uint64_t backing = r.backing + (vaddr - r.begin);
				for (const auto& k: m_known) {
					if (k.backing == backing && k.size == size) {
						out = k.pieces;
						return true;
					}
				}
			}
		}
		std::lock_guard<std::mutex> lock(m_lock);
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
		if (ok && covered == size && size && CachePieces()) {
			// Resolve afresh under m_lock. The VA may have been rebound on a miss.
			uint64_t backing = 0;
			if (ResolveContiguousUnlocked(vaddr, size, &backing)) {
				std::lock_guard guard(m_piece_lock);
				if (m_known.size() == 16) m_known.erase(m_known.begin());
				m_known.push_back({backing, size, out});
			}
		}
		return ok && covered == size;
	}

	// Makes the blocks behind guest addresses [vaddr, vaddr + size) resident, through whichever views
	// cover them; addresses outside every view are ignored. Returns how many blocks were promoted.
	uint32_t PromoteGuestRange(uint64_t vaddr, uint64_t size) {
		std::unique_lock<std::mutex> lock(m_lock);
		VaSync                      va_sync(*this, lock);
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

	// The presenter reads display buffers through dma-bufs, which an always-valid buffer cannot export:
	// the always-valid blocks behind guest addresses [vaddr, vaddr + size) move to ordinary buffers
	// (data copied, views and GPU mappings moved over), listed in every submission again. `idle` runs
	// first, without the lock, if any block has to move: the old buffers are freed, so it must leave
	// the GPU idle. Returns how many blocks moved. Carved bytes (CarveGuestRange) are exported already
	// and move nothing: a range wholly carved returns 0 without `idle`.
	template <typename Idle>
	uint32_t ExportGuestRange(uint64_t vaddr, uint64_t size, Idle&& idle) {
		std::vector<uint64_t> indices;
		{
			std::lock_guard<std::mutex> lock(m_lock);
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
		std::unique_lock<std::mutex> lock(m_lock);
		VaSync                       va_sync(*this, lock);
		uint32_t                     moved = 0;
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

	// True when [vaddr, vaddr + size) is GPU-ready and has no unconfirmed deferred fence.
	[[nodiscard]] bool IsGpuRangeReady(uint64_t vaddr, uint64_t size) const {
		if (m_va_defer && VaDeferredPoint() > m_va_landed.load(std::memory_order_acquire)) {
			if (!m_mapping_index.ContainsReadyRange(vaddr, size)) {
				return false;
			}
		}
		return m_mapping_index.ContainsReadyRange(vaddr, size);
	}

	// Snapshot of actual storage, not a lifetime lease. A CPU view mapped to the dummy BO is
	// addressable but cannot supply IB2 commands. Never waits for the mapping writer on the
	// submission thread.
	[[nodiscard]] bool IsDirectSourceResident(uint64_t vaddr, uint64_t size) const {
		if (size == 0 || size > UINT64_MAX - vaddr) {
			return false;
		}
		std::unique_lock<std::mutex> lock(m_lock, std::try_to_lock);
		if (!lock.owns_lock() || !IsGpuRangeReady(vaddr, size)) {
			return false;
		}
		const uint64_t end = vaddr + size;
		while (vaddr < end) {
			if (const auto view = FindViewUnlocked(vaddr); view != m_views.end()) {
				if (!view->second.gpu) {
					return false;
				}
				const uint64_t len    = std::min(end, view->first + view->second.size) - vaddr;
				const uint64_t offset = view->second.offset + (vaddr - view->first);
				if (offset >= m_size || len > m_size - offset ||
				    !ForEachBackingPiece(offset, len, [&](const Bo& bo, uint64_t, uint64_t, bool resident, bool, uint64_t, uint64_t) {
					    return resident && bo.handle != 0 && bo.handle != m_dummy.handle;
				    })) {
					return false;
				}
				vaddr += len;
			} else {
				auto ext = m_external.upper_bound(vaddr);
				if (ext == m_external.begin()) {
					return false;
				}
				--ext;
				if (ext->second.end <= vaddr || (ext->second.handle == 0 && ext->second.kfd_handle == 0)) {
					return false;
				}
				const auto next = m_views.upper_bound(vaddr);
				vaddr           = std::min({end, ext->second.end, next == m_views.end() ? end : next->first});
			}
		}
		return true;
	}

	[[nodiscard]] bool DirectSourceEligible(uint64_t vaddr, uint64_t size) const {
		static const bool strict = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_DIRECT_RESIDENT");
			return v == nullptr || v[0] != '0';
		}();
		return strict ? IsDirectSourceResident(vaddr, size) : IsGpuRangeReady(vaddr, size);
	}

	// Nonblocking observation of the timeline syncobj to advance landed point without stalling.
	void RefreshVaCompletion() const {
		if (!m_va_defer || m_va_syncobj == 0) {
			return;
		}
		const uint64_t deferred = m_va_deferred.load(std::memory_order_acquire);
		if (deferred == 0 || m_va_landed.load(std::memory_order_acquire) >= deferred) {
			return;
		}
		const uint32_t handle    = m_va_syncobj;
		uint64_t       now_point = 0;
		struct drm_syncobj_timeline_array q {};
		q.handles       = reinterpret_cast<uintptr_t>(&handle);
		q.points        = reinterpret_cast<uintptr_t>(&now_point);
		q.count_handles = 1;
		if (Ioctl(DRM_IOCTL_SYNCOBJ_QUERY, &q) == 0 && now_point > 0) {
			NoteVaLanded(now_point);
		}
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

private:
	// Sample small command/label reads from the permanent alias. Stage the
	// bytes until we know the VA wasn't rebound. Larger snapshots still use
	// m_lock. CPU visibility does not grant GPU readiness.
	uint64_t TryIndexedRead(uint64_t vaddr, void* dst, uint64_t size) const {
		static const bool on = [] {
			const auto* v = std::getenv("KYTY_NATIVE_GPU_INDEX_READ");
			return v && std::strcmp(v, "1") == 0;
		}();
		uint8_t bytes[256];
		if (!on || size > sizeof(bytes) || !size || !m_alias) return 0;
		GpuMappingIndex::Range r {};
		const auto generation = m_mapping_index.Generation();
		if (!m_mapping_index.TryLookupDirect(vaddr, &r)) return 0;
		const auto n = std::min(size, r.end - vaddr);
		// Stay out of a promotion or display carve (MoveBlock) without waiting for it: the generation covers
		// rebinds, not a move of the bytes under an unchanged view. Contention falls back to the locked path.
		if (!DirectWriteEnter()) return 0;
		std::memcpy(bytes, m_alias + r.backing + (vaddr - r.begin), n);
		DirectWriteLeave();
		if (m_mapping_index.Generation() != generation) return 0;
		std::memcpy(dst, bytes, n);
		return n;
	}

public:
	// Caller pins the VA with the memory operation lock and orders APR vs AMM.
	// Clip to a published view, including at a WinMap boundary. A mover can
	// change the alias PTEs independently, so exclude it for the syscall only.
	template <typename Watched, typename Invalidate>
	uint64_t PreadAlias(int fd, uint64_t offset, uint64_t va, uint64_t size, Watched watched, Invalidate invalidate) {
		GpuMappingIndex::Range r {};
		if (!size || !m_alias || !m_mapping_index.TryLookupDirect(va, &r)) return 0;
		const auto n = std::min(size, r.end - va);
		if (!m_mapping_index.ContainsReadyRange(va, n) || watched(va, n)) return 0;
		auto* dst = m_alias + r.backing + (va - r.begin);
		if (!DirectWriteEnter()) return 0;
		const auto got = ::pread(fd, dst, n, static_cast<off_t>(offset));
		DirectWriteLeave();
		if (got <= 0) return 0;
		const auto bytes = static_cast<uint64_t>(got);
		if (watched(va, bytes)) invalidate(va, bytes);
		return bytes;
	}

	// Copies up to `size` bytes of guest memory at `vaddr` (clipped to the view holding it) through
	// the alias, which is always readable whatever the guest's own protection. Returns the bytes
	// copied, 0 when `vaddr` is not backed.
	uint64_t ReadGuest(uint64_t vaddr, void* dst, uint64_t size) const {
		if (const auto n = TryIndexedRead(vaddr, dst, size)) return n;
		std::lock_guard<std::mutex> lock(m_lock);
		auto it = FindViewUnlocked(vaddr);
		if (it == m_views.end()) {
			return 0;
		}
		const uint64_t skip = vaddr - it->first;
		const uint64_t n    = std::min(size, it->second.size - skip);
		std::memcpy(dst, m_alias + it->second.offset + skip, n);
		return n;
	}

	// ReadGuest without waiting: 0 when the lock is held elsewhere. For the PM4 translator, which must never wait on
	// this lock (its holder may be waiting on GPU work the translator still owes). Returns the bytes copied.
	uint64_t TryReadGuest(uint64_t vaddr, void* dst, uint64_t size) const {
		if (const auto n = TryIndexedRead(vaddr, dst, size)) return n;
		std::unique_lock<std::mutex> lock(m_lock, std::try_to_lock);
		if (!lock.owns_lock()) {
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
		std::lock_guard<std::mutex> lock(m_lock);
		auto it = FindViewUnlocked(vaddr);
		if (it == m_views.end()) {
			return 0;
		}
		const uint64_t skip = vaddr - it->first;
		const uint64_t n    = std::min(size, it->second.size - skip);
		std::memcpy(m_alias + it->second.offset + skip, src, n);
		return n;
	}

	// True (once) when the GPU has written into the dummy buffer since the last call, i.e. a
	// submission wrote to guest memory that was not resident; the dummy is cleared again. Call it
	// only while the GPU is idle.
	bool DummyWritten() {
		std::lock_guard<std::mutex> lock(m_lock);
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
		std::lock_guard<std::mutex>                lock(m_lock);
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
		std::lock_guard<std::mutex> lock(m_lock);
		uint64_t                    bytes = 0;
		for (const auto& [vaddr, ext]: m_external) {
			bytes += ext.end - vaddr;
		}
		return {m_external.size(), bytes};
	}

	[[nodiscard]] uint64_t ResidentBytes() const {
		std::lock_guard<std::mutex> lock(m_lock);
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
		std::lock_guard<std::mutex> lock(m_lock);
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
		InvalidatePiecesUnlocked();
		WinSettleBackingUnlocked(start, block.size);
		::fallocate(m_mem_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(start),
		            static_cast<off_t>(block.size));
		if (TimedMmap(m_alias + start, block.size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, m_mem_fd,
		              static_cast<off_t>(start)) != m_alias + start) {
			std::fprintf(stderr, "GemBacking: demote remap of block %llu failed: %s\n",
			             static_cast<unsigned long long>(index), std::strerror(errno));
			return false;
		}
		MarkVaStale();
		const bool was_listed = !block.bo.always_valid;
		RetireBoUnlocked(block.bo);
		block.resident = false;
		m_handles_gen.fetch_add(1, std::memory_order_release);
		if (was_listed) m_listed_handles_gen.fetch_add(1, std::memory_order_release);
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
		std::lock_guard<std::mutex> lock(m_lock);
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
		std::unique_lock<std::mutex> lock(m_lock);
		VaSync                      va_sync(*this, lock);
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
		const uint64_t scoped_point = va_sync.ScopedPoint();
		if (scoped_point == 0 && !va_sync.Finish()) {
			MappingPublicationFailed("external bind completion");
		}
		for (auto range: pending) {
			range.wait_point = scoped_point;
			m_mapping_index.Replace(GpuMappingIndex::Kind::External, range);
		}
		if (scoped_point != 0 && !va_sync.Finish(true)) {
			MappingPublicationFailed("external batched bind completion");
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
		std::unique_lock<std::mutex> lock(m_lock);
		if (!AlwaysValidWanted() || m_kfd_memory) {
			return false;
		}
		VaSync va_sync(*this);
		Bo     bo;
		if (!CreateBlockBo(size, &bo)) {
			return false;
		}
		const bool over_prt = PreSplitNetUnlocked(vaddr, size);
		if (!bo.always_valid || VaOp(AMDGPU_VA_OP_REPLACE, bo.handle, vaddr, 0, size, kRwxPageFlags) != 0) {
			CloseBo(bo);
			va_sync.Cancel();
			return false;
		}
		if (!MapBoPiece(bo, size, 0, size, PROT_READ | PROT_WRITE, reinterpret_cast<void*>(vaddr))) {
			std::fprintf(stderr, "GemBacking: own buffer at 0x%llx: CPU mapping failed: %s\n", static_cast<unsigned long long>(vaddr), std::strerror(errno));
			MapNetHolesUnlocked(vaddr, size, false);
			CloseBo(bo);
			va_sync.Cancel();
			return false;
		}
		if (over_prt) {
			MarkVaStale(); // a KFD queue may hold the PRT translations (zeros) of the hole
		}
		if (!va_sync.Finish()) {
			MapNetHolesUnlocked(vaddr, size, false);
			CloseBo(bo);
			return false;
		}
		m_mapping_index.Replace(GpuMappingIndex::Kind::External, {vaddr, vaddr + size, false});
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
		std::unique_lock<std::mutex>        lock(m_lock);
		VaSync                              va_sync(*this, lock);
		std::vector<GpuMappingIndex::Range> pending;
		ClearExternalRangeUnlocked(vaddr, size, pending);
		MapNetHolesUnlocked(vaddr, size, false); // CloseExternal left the net's holes PRT
		// Pure unmaps retain asynchronous behavior; only surviving re-registered tails need publication sync.
		if (!pending.empty()) {
			if (!va_sync.Finish()) {
				MappingPublicationFailed("external survivor completion");
			}
			for (const auto& range: pending) {
				m_mapping_index.Replace(GpuMappingIndex::Kind::External, range);
			}
		} else {
			va_sync.Cancel();
		}
		return true;
	}

	// The DRM file whose GPU VM holds the bindings; command submission must use the same file.
	[[nodiscard]] int DrmFd() const { return m_drm_fd; }
	// The KFD process of this VM: with KYTY_NATIVE_GPU_KFD_MEMORY its blocks are KFD buffers, and KFD
	// user-mode queues (KYTY_NATIVE_GPU_KFD_QUEUES) run in it. -1 / 0 when neither is on.
	[[nodiscard]] int      KfdFd() const { return m_kfd_fd; }
	void SetGfxDwordAlignment(bool active) { m_gfx_dword_alignment.store(active, std::memory_order_release); }
	[[nodiscard]] bool GfxDwordAlignmentActive() const { return m_gfx_dword_alignment.load(std::memory_order_acquire); }
	[[nodiscard]] bool KernelDwordAlignmentActive() const {
		return GfxDwordAlignmentActive() &&
		       (!KfdQueuesWanted() || m_kfd_dword_alignment);
	}
	// KFD queues run in this VM: buffers moved off are freed after a KFD TLB flush (ReleaseRetired).
	void SetKfdQueuesUsed() { m_kfd_queues_used.store(true, std::memory_order_release); }

	// How many times a GPU mapping the GPU may have cached was removed or replaced (FlushKfdTlb). A new
	// mapping of an address nothing mapped needs no flush, and that is most of a title's mapping;
	// counting every GEM_VA flushed (and with it preempted every KFD queue) all the time.
	[[nodiscard]] uint64_t VaChanges() const { return m_va_changes.load(std::memory_order_acquire); }
	// Post-ioctl serial, independent of the KFD stale-translation counter.
	// Used only to skip redundant pre-head flushes, never as completion.
	[[nodiscard]] uint64_t VaIssued() const { return m_va_issued.load(std::memory_order_acquire); }
	void MarkVaStale() const { m_va_changes.fetch_add(1, std::memory_order_release); }

	// (bc250) AMDGPU_VM_OP_BC250_FLUSH (linux-cachyos-bc250 0036): every page-table update of this VM issued so far
	// lands (the kernel waits up to `timeout_ms` for those still in flight; never for a job of the VM) and the TLBs of
	// the VMIDs the VM holds are invalidated through MMIO.
	static constexpr uint32_t kVmOpBc250Flush        = 0xbc25;
	static constexpr uint64_t kVmFlushOutCredited    = 1ull << 62u;
	static constexpr uint64_t kVmFlushOutWaited      = 1ull << 63u;
	// KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP (off by default; SAROS turns it on in title-defaults/PPSA07631.json): after a
	// mapping change the kernel lets the update land and invalidates the TLBs of the VM's gfx and KFD VMIDs
	// (LiveVmFlush), so KFD work that is already queued translates through the new page tables, as on the PS5.
	// =1: KFD VMIDs only while KFD work is queued or being submitted; otherwise next KFD submission pays theirs.
	// =2: after every mapping change, whatever the queues hold.
	// =3: as 1, but fresh mappings only need their normal page-table publication wait.
	static int KfdFlushOnMapMode() {
		static const int mode = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP");
			return v == nullptr || v[0] == '\0' || v[0] == '0' ? 0 : (v[0] == '2' ? 2 : v[0] == '3' ? 3 : 1);
		}();
		return mode;
	}
	static bool KfdFlushOnMap() { return KfdFlushOnMapMode() != 0; }
	// VaChanges() a flush after a mapping change has covered on the KFD VMIDs: a KFD submission needs no flush of its
	// own up to it.
	[[nodiscard]] uint64_t KfdFlushedChanges() const { return m_kfd_flushed_changes.load(std::memory_order_acquire); }
	struct FlushMapStats {
		std::atomic<uint64_t> calls {0}, fails {0}, retries {0}, skipped {0}, paid {0}, ns {0}, max_ns {0}, last_report {0};
		std::atomic<uint64_t> fresh {0};
	};
	static FlushMapStats& FlushStats() {
		static FlushMapStats st;
		return st;
	}
	bool AfterMap(uint64_t point, uint32_t first_ms = 8) const {
		if (m_live_flush.load(std::memory_order_relaxed) < 0) {
			return false; // a kernel without the op: as with the switch off
		}
		m_flush_owed.store(true);
		if (KfdFlushOnMapMode() != 2 && !KfdBusy::Busy()) {
			FlushStats().skipped.fetch_add(1, std::memory_order_relaxed);
			return FlushAfterMap(point, first_ms, false);
		}
		m_flush_owed.store(false);
		return FlushAfterMap(point, first_ms, true);
	}
	// Before a KFD submission (KfdBusy::submitting raised): the flush mapping changes left while nothing was queued.
	void PayOwedFlush() const {
		if (m_live_flush.load(std::memory_order_relaxed) >= 0 && m_flush_owed.load() && m_flush_owed.exchange(false)) {
			FlushStats().paid.fetch_add(1, std::memory_order_relaxed);
			FlushAfterMap(m_va_deferred.load(std::memory_order_acquire), 8, true);
		}
	}
	bool FlushAfterMap(uint64_t point, uint32_t first_ms, bool kfd = true) const {
		FlushMapStats&  st      = FlushStats();
		uint64_t        out     = 0;
		const uint64_t  changes = VaChanges();
		struct timespec t0 {}, t1 {};
		clock_gettime(CLOCK_MONOTONIC, &t0);
		int r = LiveVmFlush(first_ms, kfd, &out);
		if (r == -ETIMEDOUT) {
			r                = LiveVmFlush(100, kfd, &out);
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
			             "%llu of them for the gfx VMIDs only (no KFD work queued), %llu paid at a KFD submission, %llu retries, %llu failed, %llu fresh changes skipped, gfx VMIDs 0x%04llx, KFD VMIDs 0x%04llx\n",
			             KfdFlushOnMapMode(), static_cast<unsigned long long>(n), static_cast<double>(total) / 1e6, static_cast<double>(total) / 1e3 / static_cast<double>(n),
			             static_cast<double>(st.max_ns.load(std::memory_order_relaxed)) / 1e3, static_cast<unsigned long long>(st.skipped.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(st.paid.load(std::memory_order_relaxed)), static_cast<unsigned long long>(st.retries.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(st.fails.load(std::memory_order_relaxed)),
			             static_cast<unsigned long long>(st.fresh.load(std::memory_order_relaxed)), static_cast<unsigned long long>(out & 0xffffu),
			             static_cast<unsigned long long>((out >> 16u) & 0xffffu));
		}
		return r == 0;
	}
	int LiveVmFlush(uint32_t timeout_ms, bool kfd = false, uint64_t* out = nullptr) const {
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
			if (m_live_flush.exchange(-1, std::memory_order_relaxed) >= 0)
				std::fprintf(stderr, "GemBacking: live VM flush unavailable (%s)\n", std::strerror(-r));
			return -EOPNOTSUPP;
		}
		const uint64_t flags = r == 0 ? vm.out.flags : 0;
		if (r == 0) {
			int unknown = 0;
			if (m_live_flush.compare_exchange_strong(unknown, 1, std::memory_order_relaxed)) {
				std::fprintf(stderr, "GemBacking: live VM flush on (AMDGPU_VM_OP_BC250_FLUSH): gfx VMIDs 0x%04llx, KFD VMIDs 0x%04llx, %s, %.1f us\n",
				             static_cast<unsigned long long>(flags & 0xffffu), static_cast<unsigned long long>((flags >> 16u) & 0xffffu),
				             (flags & kVmFlushOutCredited) != 0 ? "credited" : "not credited", static_cast<double>(ns) / 1e3);
			}
		} else if (m_lf_errors_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
			std::fprintf(stderr, "GemBacking: live VM flush failed: %s after %.1f ms\n", std::strerror(-r), static_cast<double>(ns) / 1e6);
		}
		if (out != nullptr) {
			*out = flags;
		}
		return r;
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
		uint64_t cur = m_last_flushed_va_changes.load(std::memory_order_relaxed);
		while (cur < flushed_changes &&
		       !m_last_flushed_va_changes.compare_exchange_weak(cur, flushed_changes, std::memory_order_release, std::memory_order_relaxed)) {
		}
		std::unique_lock<std::mutex> lock(m_lock, std::try_to_lock);
		if (!lock.owns_lock()) {
			return;
		}
		DrainRetiredUnlocked(m_last_flushed_va_changes.load(std::memory_order_acquire));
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
		std::lock_guard<std::mutex> lock(m_lock);
		if (m_kfd_fd < 0 || (m_tlb_bo.kfd_handle == 0 && !CreateKfdBo(4096, &m_tlb_bo))) {
			return false;
		}
		struct kfd_ioctl_map_memory_to_gpu_args mp {};
		mp.handle               = m_tlb_bo.kfd_handle;
		mp.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&m_kfd_gpu);
		mp.n_devices            = 1;
		return KfdIoctl(AMDKFD_IOC_MAP_MEMORY_TO_GPU, &mp) == 0;
	}
	[[nodiscard]] uint32_t KfdGpuId() const { return m_kfd_gpu; }

	// A KFD buffer for someone else's use (the submitter's IB buffer with KFD queues): imported into
	// DrmFd() as `*handle`, CPU-mappable through `*dmabuf_fd`, and at `*kfd_va` in the GPU VM, where KFD
	// keeps it valid. `uncached`: uncached on the GPU, like a render-node IB buffer. False without KFD
	// memory. FreeKfdBuffer undoes it.
	bool CreateKfdBuffer(uint64_t size, bool uncached, uint32_t* handle, int* dmabuf_fd, uint64_t* kfd_va, uint64_t* kfd_handle) {
		std::lock_guard<std::mutex> lock(m_lock);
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

    // For drained private FG buffers only. No translator or GEM backing mutex may be held here.
    // Keep ownership on failure; a partially unmapped buffer must never be reused.
    bool TryFreeDrainedKfdBuffer(uint32_t handle, int dmabuf_fd, uint64_t kfd_handle) const {
        if (kfd_handle == 0) return false;
        kfd_ioctl_unmap_memory_from_gpu_args um {};
        um.handle = kfd_handle;
        um.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&m_kfd_gpu);
        um.n_devices = 1;
        const int ur = KfdIoctl(AMDKFD_IOC_UNMAP_MEMORY_FROM_GPU, &um);
        if (ur != 0 || um.n_success != 1) {
            std::fprintf(stderr,"[live FG] KFD unmap failed: %d (%u devices)\n",ur,um.n_success);
            return false;
        }
        kfd_ioctl_free_memory_of_gpu_args fr {};
        fr.handle = kfd_handle;
        const int rr = KfdIoctl(AMDKFD_IOC_FREE_MEMORY_OF_GPU, &fr);
        if (rr != 0) {
            std::fprintf(stderr,"[live FG] KFD free failed: %d\n",rr);
            return false;
        }
        if (handle) GemClose(handle);
        if (dmabuf_fd >= 0) ::close(dmabuf_fd);
        return true;
    }

	// Every GEM buffer a submission must list as resident: the resident blocks (unless always valid),
	// the dummy, the external ranges and the carves (never always valid: an always-valid buffer cannot be
	// exported for the display, so each submission validates them). Grows as blocks are promoted.
	// While another thread holds m_lock (a GEM_VA can wait in the kernel for the GPU work that maps
	// the old range, and that work may be waiting for the very submission asking here: My First Gran
	// Turismo deadlocked so), the last list is returned. A block promoted meanwhile is listed by the
	// next submission; always-valid blocks are never listed.
	[[nodiscard]] uint64_t ListedHandlesGen() const { return m_listed_handles_gen.load(std::memory_order_acquire); }
	[[nodiscard]] std::vector<uint32_t> CreatedHandles(bool* fresh = nullptr) const {
		// #67: optional generation cache. Fresh callers still take m_lock.
		static const bool cache = [] { const char* v=std::getenv("KYTY_NATIVE_GPU_HANDLES_CACHE"); return v && v[0]=='1'; }();
		if (cache && fresh == nullptr) {
			std::lock_guard<std::mutex> last(m_handles_mutex);
			if (m_last_handles_gen == m_handles_gen.load(std::memory_order_acquire)) return m_last_handles;
		}
		if (fresh != nullptr) {
			*fresh = false;
		}
		std::unique_lock<std::mutex> lock(m_lock, std::try_to_lock);
		if (!lock.owns_lock()) {
			{
				std::lock_guard<std::mutex> last(m_handles_mutex);
				if (!m_last_handles.empty() || (cache && m_last_handles_gen != 0)) {
					return m_last_handles;
				}
			}
			// Never acquire m_lock while holding m_handles_mutex: the snapshot publisher takes them in opposite order.
			lock.lock();
		}
		if (fresh != nullptr) {
			*fresh = true;
		}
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
			m_last_handles = handles;
			m_last_handles_gen = m_handles_gen.load(std::memory_order_acquire);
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
		std::lock_guard<std::mutex> lock(m_lock);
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
		if (size == 0 || out == nullptr) {
			return false;
		}
		if (((vaddr | size) & (kCarvePage - 1)) != 0) {
			std::fprintf(stderr, "GemBacking: display buffer 0x%llx (+0x%llx) not carved: not page aligned\n",
			             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size));
			return false;
		}
		std::unique_lock<std::mutex> lock(m_lock);
		VaSync                      va_sync(*this, lock);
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
			++c->second.registrations;
			*out                 = CarveInfo {c->second.bo.dmabuf_fd, c->second.bo.handle, c->second.size, b - c->first};
			return true;
		}
		std::vector<uint64_t> replaced; // backing starts of the carves this one replaces
		uint64_t              replaced_bytes = 0;
		bool                  replaceable    = true;
		if (CarveOverlapsUnlocked(b, size)) {
			for (const auto& [at, carve]: m_carves) {
				if (at < b + size && at + carve.size > b) {
					if (carve.registrations != 0 || at < b || at + carve.size > b + size) {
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
		WinSettleBackingUnlocked(b, size);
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
			for (const auto& [view_addr, view]: m_views) {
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
				TimedMunmap(p, n);
			}
			if (job->bo_cpu != nullptr) {
				TimedMunmap(job->bo_cpu, size);
			}
			CloseBo(bo);
			return false;
		}
		InvalidatePiecesUnlocked();
		RunOnMover(job.get());
		if (!job->moved) {
			MappingPublicationFailed("CPU display carve");
		}
		for (const auto& [p, n]: sources) {
			TimedMunmap(p, n);
		}
		TimedMunmap(job->bo_cpu, size);
		// GPU mappings of every view of the range now map the carve. Plain page flags: the coherent MTYPE
		// is for system memory the CPU shares, and the CPU does not share display buffers.
		{
			VaBatch batch(*this);
			for (size_t i = 0; i < gpu_pieces.size(); i++) {
				if (VaOp(AMDGPU_VA_OP_REPLACE, bo.handle, gpu_pieces[i].first, gpu_pieces[i].second, gpu_lengths[i]) != 0) {
					MappingPublicationFailed("GPU display carve alias");
				}
			}
			if (batch.Flush() != 0) {
				MappingPublicationFailed("GPU display carve batch");
			}
		}
		if (!va_sync.Finish()) {
			MappingPublicationFailed("display carve completion");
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
		m_carves[b] = Carve {bo, size, 1, gtt};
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
		std::lock_guard<std::mutex> lock(m_lock);
		uint64_t                    b = 0;
		if (size == 0 || !ResolveContiguousUnlocked(vaddr, size, &b)) {
			return;
		}
		if (const auto c = FindCarveUnlocked(b); c != m_carves.end() && b + size <= c->first + c->second.size) {
			if (registered) ++c->second.registrations;
			else if (c->second.registrations != 0) --c->second.registrations;
		}
	}

	// True when guest [vaddr, vaddr + size) lies wholly in one carve.
	[[nodiscard]] bool IsCarved(uint64_t vaddr, uint64_t size) const {
		std::lock_guard<std::mutex> lock(m_lock);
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
		std::lock_guard<std::mutex> lock(m_lock);
		return m_carved_bytes;
	}

private:
	// Irreversible backing changes may already have modified CPU aliases and GPU page tables.
	// Returning success (or ordinary allocation failure) is unsafe without full rollback.
	[[noreturn]] static void MappingPublicationFailed(const char* operation) {
		std::fprintf(stderr, "GemBacking: %s failed after VM mutation; mapping state indeterminate\n", operation);
		std::fflush(stderr);
		std::abort();
	}

	struct Bo {
		uint32_t handle       = 0;  // in m_drm_fd
		int      dmabuf_fd    = -1; // -1 for an always-valid buffer
		uint64_t kfd_handle   = 0;  // the KFD allocation behind `handle` (KFD memory), 0 otherwise
		uint64_t mmap_offset  = 0;  // an always-valid buffer's DRM mmap offset
		bool     always_valid = false;
        bool garlic_wc = false;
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
		uint32_t registrations = 0; // concurrent labels may refer to the same carve
		bool     gtt        = false; // a GTT carve for the presenter's import (KYTY_PRESENT_IMPORT_GTT), never scanned out
	};
	static constexpr uint64_t kCarvePage = 4096;
	// A guest view: `size` bytes of the backing from `offset`, mapped at the key address; `gpu` when
	// it is also mapped into the GPU VM.
	struct View {
		uint64_t size   = 0;
		uint64_t offset = 0;
		bool     gpu    = false;
		bool     replaced_gpu = false;
		uint64_t gen    = 0;
	};

	GemBacking() = default;
	friend struct GemBackingMappingTest;

	int Ioctl(unsigned long request, void* arg) const {
		const HostCallTimer timer {_IOC_NR(request) == DRM_COMMAND_BASE + DRM_AMDGPU_GEM_VA ? HostCallTimes::GemVa
		                           : request == DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT                ? HostCallTimes::VaWait
		                                                                                        : HostCallTimes::OtherIoctl};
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
            if (v == nullptr || v[0] != '1') return false;
            FILE* f = std::fopen("/sys/module/amdgpu/parameters/bc250_prt_remainder", "re");
            if (!f) return false;
            int c = std::fgetc(f); std::fclose(f);
            return c == 'Y' || c == '1';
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
	int VaReplace(const Bo& bo, uint64_t vaddr, uint64_t offset_in_bo, uint64_t backing, uint64_t size) const {
		if (m_coherent.empty() || MtypeFlags() != 0) {
			return VaOp(AMDGPU_VA_OP_REPLACE, bo.handle, vaddr, offset_in_bo, size, kRwxPageFlags, bo.always_valid);
		}
		int      r    = 0;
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
			const int      one = VaOp(AMDGPU_VA_OP_REPLACE, bo.handle, vaddr + done, offset_in_bo + done, len,
			                         coherent ? kRwxPageFlags | CoherentMtype() : kRwxPageFlags, bo.always_valid);
			r                  = r != 0 ? r : one;
			done += len;
		}
		return r;
	}

	// GEM_VA's page-table update runs on the SDMA after the ioctl returns. A CS job waits for it, a KFD queue does not:
	// GT7 mapped new blocks while loading a race and its compute waves read them before their entries were written
	// (SQC and TCP faults in VMID 8, the gfx ring hung behind them). Each VaOp puts its update's fence on a timeline
	// syncobj, and a mapping call returns once the last one signaled (VaSync), as the PS5 writes the GPU page tables
	// at map time. Bounded at 50 ms: an update may wait for GPU work, which may wait for the caller.
	void InitVaTimeline() {
		struct drm_syncobj_create c {};
		if (Ioctl(DRM_IOCTL_SYNCOBJ_CREATE, &c) != 0) {
			return;
		}
		m_va_syncobj = c.handle;
		// A CLEAR of a range nothing maps is a no-op that still installs a fence where the kernel takes the timeline.
		if (VaOp(AMDGPU_VA_OP_CLEAR, 0, kVaProbeAddress, 0, 0x1000) != 0 || !WaitVaUpdates(200)) {
			std::fprintf(stderr, "GemBacking: no GEM_VA update fences from this kernel; mappings return before their page "
			                     "table updates\n");
			struct drm_syncobj_destroy d {};
			d.handle = m_va_syncobj;
			Ioctl(DRM_IOCTL_SYNCOBJ_DESTROY, &d);
			m_va_syncobj = 0;
		}
		InitVa2();
		InitVaExplicit();
	}

	// The BC-250 GEM_VA2 kernel's capability markers: amdgpu.bc250_va2_abi (semantics version, read-only) and
	// amdgpu.bc250_va2 (the switch). -1 when the parameter does not exist (any other kernel).
	static int ReadAmdgpuIntParam(const char* name) {
		char path[128];
		std::snprintf(path, sizeof(path), "/sys/module/amdgpu/parameters/%s", name);
		FILE* f = std::fopen(path, "re");
		if (f == nullptr) {
			return -1;
		}
		int v = -1;
		if (std::fscanf(f, "%d", &v) != 1) {
			v = -1;
		}
		std::fclose(f);
		return v;
	}
	static constexpr int kVa2Abi = 1; // the semantics this code relies on (see the kernel's amdgpu_bc250_va2.h)

	// GEM_VA2, opt-in (KYTY_NATIVE_GPU_VA2=1), on a 7.3 kernel whose amdgpu reports bc250_va2_abi == 1 and
	// bc250_va2 == 1: the BC-250 implementation at 0x1B (MAP/REPLACE of always-valid buffers and PRT, the batch
	// validated before anything changes, one page-table update per batch). No DRM version check: the version does
	// not say which GEM_VA2 semantics a kernel has. Probed with a 2-op PRT REPLACE batch on InitVaTimeline's
	// address, verifying the timeline fence before enabling, then cleared.
	void InitVa2() {
		const char* on   = std::getenv("KYTY_NATIVE_GPU_VA2");
		const char* expl = std::getenv("KYTY_NATIVE_GPU_VA_EXPLICIT");
		if (on == nullptr || on[0] != '1' || (expl != nullptr && expl[0] == '0') || !AlwaysValidWanted()) {
			return;
		}
		struct utsname u {};
		const int      abi = ReadAmdgpuIntParam("bc250_va2_abi");
		const int      sw  = ReadAmdgpuIntParam("bc250_va2");
		if (::uname(&u) != 0 || std::strncmp(u.release, "7.3.", 4) != 0 || abi != kVa2Abi || sw != 1) {
			std::fprintf(stderr, "GemBacking: GEM_VA2 not used (kernel %s, bc250_va2_abi=%d, bc250_va2=%d; needs 7.3.*, %d, 1)\n",
			             u.release, abi, sw, kVa2Abi);
			return;
		}
		if (m_va_syncobj == 0) {
			return;
		}
		struct drm_version ver {};
		(void)Ioctl(DRM_IOCTL_VERSION, &ver); // for the log line only
		GemVaMapping maps[2] {{0, AMDGPU_VA_OP_REPLACE, AMDGPU_VM_PAGE_PRT, 0, kVaProbeAddress, 0, 0x1000},
		                      {0, AMDGPU_VA_OP_REPLACE, AMDGPU_VM_PAGE_PRT, 0, kVaProbeAddress + 0x1000, 0, 0x1000}};
		const uint64_t point = m_va_point + 1;
		GemVa2         request {};
		request.num_mappings        = 2;
		request.mappings            = reinterpret_cast<uintptr_t>(maps);
		request.num_syncobjs_out    = 1;
		request.syncobjs_out        = reinterpret_cast<uintptr_t>(&m_va_syncobj);
		request.timeline_points_out = reinterpret_cast<uintptr_t>(&point);
		const int rc                = Ioctl(kIoctlGemVa2, &request);
		bool      landed            = false;
		if (rc == 0) {
			m_va_point = point;
			landed     = WaitVaUpdates(200);
		} else if (rc == -EIO) {
			m_va_point = point; // committed: the kernel signalled the point; never reuse it
		}
		const bool cleared = VaOp(AMDGPU_VA_OP_CLEAR, 0, kVaProbeAddress, 0, 0x2000) == 0 && WaitVaUpdates(200);
		m_va2              = landed && cleared;
		std::fprintf(stderr, "GemBacking: GEM_VA2 probe ioctl=%d fence=%d cleanup=%d on amdgpu %d.%d %s\n",
		             rc, landed ? 1 : 0, cleared ? 1 : 0, ver.version_major, ver.version_minor, u.release);
	}

	// Every GEM_VA carries AMDGPU_VM_EXPLICIT_SYNC (KYTY_NATIVE_GPU_VA_EXPLICIT=0: none), as the PS5 kernel writes page
	// tables without waiting for the GPU. Without it an unmap or a REPLACE (a promotion off the dummy, a view
	// rebound) waits in the kernel for every CS job of this VM (EQ_OWNER), and the one SDMA entity runs page-table
	// updates in order, so every update behind it waits too (50 ms and more under GT7's loads). The kernel honours
	// it for a freed mapping only when its buffer is always valid or the mapping is PRT (amdgpu_vm.c,
	// amdgpu_vm_update_ctx_add_freed_mapping): the blocks and the dummy are, external ranges stay implicit. Unmaps
	// then leave PRT behind (UnbindView). Needs map residency (always-valid blocks); probed with a CLEAR.
	void InitVaExplicit() {
		const char* v = std::getenv("KYTY_NATIVE_GPU_VA_EXPLICIT");
		if ((v != nullptr && v[0] == '0') || !AlwaysValidWanted()) {
			return;
		}
		m_va_flag10 = true;
		if (VaOp(AMDGPU_VA_OP_CLEAR, 0, kVaProbeAddress, 0, 0x1000) != 0) {
			m_va_flag10 = false;
		}
		m_va_explicit = m_va_flag10 || m_va2;
		if (!m_va_explicit) {
			std::fprintf(stderr, "GemBacking: this kernel takes no AMDGPU_VM_EXPLICIT_SYNC; page-table updates sync implicitly\n");
			return;
		}
		std::fprintf(stderr, "GemBacking: page-table updates with explicit sync (%s; KYTY_NATIVE_GPU_VA_EXPLICIT=0 turns it off); unmaps leave PRT\n",
		             m_va2 ? (m_va_flag10 ? "GEM_VA2 batches, GEM_VA flag for CLEAR" : "GEM_VA2 batches, CLEAR implicit")
		                   : "GEM_VA flag");
	}
public:
	void DeferVaPoint(uint64_t point) const {
		uint64_t cur = m_va_deferred.load(std::memory_order_relaxed);
		while (cur < point && !m_va_deferred.compare_exchange_weak(cur, point, std::memory_order_release, std::memory_order_relaxed)) {
		}
		m_va_deferred_n.fetch_add(1, std::memory_order_relaxed);
	}
	void NoteVaLanded(uint64_t point) const {
		uint64_t cur = m_va_landed.load(std::memory_order_relaxed);
		while (cur < point && !m_va_landed.compare_exchange_weak(cur, point, std::memory_order_release, std::memory_order_relaxed)) {
		}
		m_mapping_index.Confirm(point);
	}
	[[nodiscard]] uint64_t VaDeferredPoint() const { return m_va_deferred.load(std::memory_order_acquire); }
	[[nodiscard]] bool     VaDeferEnabled() const { return m_va_defer; }
	// Waits until deferred page-table updates up to `upto` have landed before KFD TLB flush / submission.
	bool WaitVaDeferred(uint64_t upto = ~0ull) const {
		const uint64_t point = std::min(m_va_deferred.load(std::memory_order_acquire), upto);
		if (point == 0 || m_va_syncobj == 0 || m_va_landed.load(std::memory_order_acquire) >= point) {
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
		w.timeout_nsec  = start + static_cast<int64_t>(50) * 1000000;
		w.count_handles = 1;
		w.flags         = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
		const int r     = Ioctl(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w);
		m_va_kfd_wait_n.fetch_add(1, std::memory_order_relaxed);
		if (r == 0) {
			NoteVaLanded(point);
			return true;
		}
		m_va_kfd_timeouts.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
private:
	// Waits for the page-table update of the last VaOp, or of timeline point `at` when not 0 (taken under m_lock by a
	// caller that no longer holds it), up to `timeout_ms`. False on a timeout or an error.
	// Default 2000 ms tolerates transient SDMA bursts during large boot streaming without falsely failing closed.
	bool WaitVaUpdates(int timeout_ms = 2000, uint64_t at = 0) const {
		if (m_va_syncobj == 0) {
			return true;
		}
		Common::DebugCounters::ScopedTimer va_wait_timer(Common::DebugCounters::Counter::VaWaits,
		                                                 Common::DebugCounters::Counter::VaWaitNs);
		const uint32_t handle = m_va_syncobj;
		const uint64_t point  = at != 0 ? at : m_va_point;
		const bool     locked = at == 0; // the recent ops below are read only under m_lock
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
		m_va_waits++;
		if (r == 0) {
			NoteVaLanded(point);
		}
		if (r != 0 || (!Common::QuietPlay() && ms > 2.0)) {
			if (m_va_slow++ < 24) {
				std::string ops;
				for (uint64_t k = point >= 6 ? point - 5 : 1; locked && k <= point; k++) {
					const auto& e = m_va_recent[k % m_va_recent.size()];
					if (e.point == k) {
						char one[64];
						char batch[16] = "";
						if (e.count > 1) {
							std::snprintf(batch, sizeof(batch), "x%u", e.count);
						}
						std::snprintf(one, sizeof(one), " %llu:%s%s%s/%lluK", static_cast<unsigned long long>(k),
						              e.op == AMDGPU_VA_OP_REPLACE ? "R" : e.op == AMDGPU_VA_OP_CLEAR ? "C" : e.op == AMDGPU_VA_OP_MAP ? "M" : "U",
						              e.target == 2 ? "dummy" : e.target == 1 ? "bo" : "", batch, static_cast<unsigned long long>(e.size >> 10u));
						ops += one;
					}
				}
				std::fprintf(stderr, "GemBacking: page table update of GEM_VA %llu %s after %.1f ms (%llu waits so far); ops%s\n",
				             static_cast<unsigned long long>(point), r != 0 ? "NOT signaled" : "signaled", ms,
				             static_cast<unsigned long long>(m_va_waits.load()), ops.c_str());
			}
		}
		return r == 0;
	}
	// In a mapping call, after its lock: on leaving, waits for the page-table updates its VaOps started (and every
	// one before them, which run in order). Explicit Finish() returns whether the wait succeeded (or cleanly deferred
	// under KYTY_NATIVE_GPU_VA_DEFER=1). Unchecked destructor waits fail closed if the fence times out.
	// At the end of the call the wait comes after the call's lock is released (VaSync::Finish(true)). Inside a
	// DeferVaSync scope (KYTY_AMM_VA_BATCH) the calls of this thread record their points and the scope's end waits
	// once for the highest, failing closed like a single call.
	struct DeferredVaState {
		const GemBacking* gem   = nullptr;
		uint64_t          point = 0;
		uint32_t          depth = 0;
		bool              stale = false;
	};
	static DeferredVaState& DeferredVa() {
		thread_local DeferredVaState state {};
		return state;
	}

	struct VaSync {
		const GemBacking&             g;
		const uint64_t                start;
		const uint64_t                changes;
		bool                          on;
		bool                          defer = false;
		bool                          replaces_cached = false;
		std::unique_lock<std::mutex>* lock  = nullptr;
		explicit VaSync(const GemBacking& b, bool wait = true): g(b), start(b.m_va_point), changes(b.VaChanges()), on(wait) {}
		VaSync(const GemBacking& b, std::unique_lock<std::mutex>& l, bool wait = true)
		    : g(b), start(b.m_va_point), changes(b.VaChanges()), on(wait), lock(&l) {}
		~VaSync() {
			if (!Finish(true)) {
				MappingPublicationFailed("unchecked VA completion");
			}
		}
		void Cancel() { on = false; }
		[[nodiscard]] uint64_t ScopedPoint() const {
			const auto& batch = DeferredVa();
			if (on && g.m_va_syncobj != 0 && batch.depth != 0 && batch.gem == &g &&
			    !(defer && g.m_va_defer) && g.m_va_point != start) {
				return g.m_va_point;
			}
			return 0;
		}
		bool Finish(bool release = false) {
			bool ok = true;
			if (on && g.m_va_point != start) {
				const uint64_t point = g.m_va_point;
				auto&          d     = DeferredVa();
				// Classify while the mapping lock is still held. Retain the normal waits and deferral.
				const int mode = KfdFlushOnMapMode();
				const bool flush = mode != 0 && (mode != 3 || replaces_cached || g.VaChanges() != changes);
				if (mode == 3 && !flush) {
					FlushStats().fresh.fetch_add(1, std::memory_order_relaxed);
				}
				if (defer && g.m_va_defer) {
					g.DeferVaPoint(point);
					if (flush) {
						if (release && lock != nullptr && lock->owns_lock()) {
							lock->unlock();
						}
						g.AfterMap(point, 8u);
					}
				} else if (release && ScopedPoint() != 0) {
					// KYTY_AMM_VA_BATCH: the outermost DeferVaSync scope of this thread waits for the highest point.
					if (point > d.point) {
						d.point = point;
					}
					d.stale |= replaces_cached || g.VaChanges() != changes;
					if (lock != nullptr && lock->owns_lock()) {
						lock->unlock();
					}
					if (flush) {
						g.AfterMap(point, 8u);
					}
				} else if (release && lock != nullptr && lock->owns_lock()) {
					lock->unlock();
					if (!(flush && g.AfterMap(point, 50u))) {
						ok = g.WaitVaUpdates(2000, point);
					}
				} else {
					if (!(flush && g.AfterMap(point, 50u))) {
						ok = g.WaitVaUpdates();
					}
				}
			}
			on = false;
			return ok;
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

	// AMDGPU_GEM_VA2 request layout (Natalie Vock's series, as in Valve's SteamOS 7.3) at 0x1B, as the BC-250 7.3
	// kernel implements it (bc250_va2_abi 1): an array of MAP/REPLACE ops in one ioctl, validated as a whole before
	// any change, written with one page-table update and one TLB flush, one timeline point for the batch. Errors:
	// anything but -EIO means nothing was applied and the point was not signalled; -EIO means the batch was applied
	// but not all page tables could be written: fatal. 0x1B is AMDGPU_UALINK_HANDLE from Linux 7.4 on: InitVa2 only
	// probes a 7.3 kernel that reports the ABI.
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
	// Encoded with the request's own size (56 bytes): the kernel copies exactly the object.
	static constexpr unsigned long kIoctlGemVa2 = DRM_IOW(DRM_COMMAND_BASE + 0x1B, GemVa2);
	static constexpr size_t        kVa2MaxOps   = 512; // the kernel takes up to 1024 per call

	// A mapping call batches compatible ops for one WinMap window or GEM_VA2.
	// Declared after the call's VaSync, so it flushes before VaSync waits. Any other
	// VaOp flushes what is queued first, so the kernel sees the ops in their order. Inside a U1 bind batch of the
	// calling thread (BeginBindBatch) the queued ops are held across mapping calls until EndBindBatch (U1+GEM_VA2).
	struct VaBatch {
		const GemBacking& g;
		bool              on = true;
		explicit VaBatch(const GemBacking& b): g(b) { g.m_va_batch_depth++; }
		~VaBatch() { Flush(); }
		int Flush() {
			if (!on) {
				return 0;
			}
			on = false;
			return --g.m_va_batch_depth == 0 && !g.VaHeld() ? g.FlushVaBatch() : 0;
		}
		VaBatch(const VaBatch&)            = delete;
		VaBatch& operator=(const VaBatch&) = delete;
	};

	// One ordered queue under m_lock. Never hold a WinMap batch across a checked
	// bind, a handle change or a lock release. U1+VA2 keeps its cross-call VA2 queue.
	int VaOp(uint32_t op, uint32_t handle, uint64_t vaddr, uint64_t offset_in_bo, uint64_t size,
	         uint32_t page_flags = kRwxPageFlags, bool always_valid = false) const {
		if (!m_va2 && handle != 0 && op == AMDGPU_VA_OP_REPLACE && PresplitExactWanted() && PrtNetOnUnlocked() && PrtNetSplit()) {
			if (const int split = PreparePrtReplaceUnlocked(vaddr, size); split != 0) {
				return split;
			}
			// Exact pre-splits are separate page-table updates on the legacy path.
			if (m_va_window >= 0) {
				if (const int rc = FlushVaBatch(); rc != 0) {
					return rc;
				}
			}
		}
		int window = -1;
		if (const auto* w = Win(); w != nullptr && !m_win_gpu_off && !VaHeld() && w->Overlaps(vaddr, size)) {
			// Keep a single GPU replacement indivisible at window boundaries.
			const int i = w->Find(vaddr);
			if (i < 0 || size > w->At(i).size - (vaddr - w->At(i).va)) {
				WinNote(WinMap::kPassEdge, "GPU mapping crosses a window boundary");
			} else if (op == AMDGPU_VA_OP_REPLACE && handle != 0) {
				if (!always_valid) {
					WinNote(WinMap::kPassHandle, "buffer is not always valid");
				} else if (page_flags & ~WinMap::Uapi::kGpuMapFlags) {
					WinNote(WinMap::kPassFlags, "unsupported GPU mapping flags");
				} else {
					window = i;
				}
			} else if (op == AMDGPU_VA_OP_CLEAR || (op == AMDGPU_VA_OP_REPLACE && page_flags == AMDGPU_VM_PAGE_PRT)) {
				window = i;
			} else {
				WinNote(WinMap::kPassKind, "unsupported VA operation");
			}
		}
		if (!m_va_batch.empty() && window != m_va_window) {
			if (const int rc = FlushVaBatch(); rc != 0) {
				return rc;
			}
			if (m_win_gpu_off) {
				window = -1;
			}
		}
		// CLEAR and UNMAP must never enter GEM_VA2 on 7.3.
		if (window >= 0 || (m_va2 && (op == AMDGPU_VA_OP_REPLACE || op == AMDGPU_VA_OP_MAP))) {
			if (m_va_trace != nullptr) {
				m_va_trace->push_back({op, handle, vaddr, size, page_flags});
			}
			m_va_window = window;
			m_va_batch.push_back({handle, op, page_flags, 0, vaddr, offset_in_bo, size});
			const size_t limit = window < 0 ? kVa2MaxOps : (WinBatching() ? Win()->MaxOps() : 1);
			if (m_va_batch.size() >= limit) {
				return FlushVaBatch();
			}
			return m_va_batch_depth == 0 && !VaHeld() ? FlushVaBatch() : 0;
		}
		if (!m_va_batch.empty()) {
			if (const int rc = FlushVaBatch(); rc != 0) {
				return rc;
			}
		}
		return IssueGemVa(op, handle, vaddr, offset_in_bo, size, page_flags);
	}

	int FlushWinBatch(uint32_t i) const {
		namespace U = WinMap::Uapi;
		auto& ops = Win()->At(i).gpu_ops;
		ops.clear();
		uint64_t bytes = 0;
		for (const auto& m: m_va_batch) {
			const bool map = m.handle != 0;
			ops.push_back({m.va, m.map_size, map ? m.offset_in_bo : 0, m.handle, map ? U::kMap : U::kUnmap,
			               U::kSkipCpu, m.operation == AMDGPU_VA_OP_CLEAR ? 0u : m.flags});
			bytes += m.map_size;
		}
		uint64_t point = 0;
		uint32_t done = 0, fail = ~0u;
		const auto n = static_cast<uint32_t>(ops.size());
		// Even an unsuccessful attempt may have attached a fence. Never reuse
		// its number, and never publish an unconfirmed point as m_va_point.
		m_win_attempt = std::max(m_va_point, m_win_attempt);
		const int rc = Win()->Submit(i, ops.data(), n, m_va_explicit ? kVmExplicitSync : 0u,
		                             m_va_syncobj, &m_win_attempt, &point, &done, &fail, true);
		ops.clear();
		if (rc == 0 && point == m_win_attempt && done == n) {
			m_va_issued.fetch_add(1, std::memory_order_release);
			const auto& last = m_va_batch.back();
			m_va_point = point;
			m_va_recent[point % m_va_recent.size()] = {point, last.operation,
			                                           last.handle == m_dummy.handle ? 2u : last.handle != 0 ? 1u : 0u, bytes, n};
			for (const auto& m: m_va_batch) {
				TrackPrtPiecesUnlocked(m.operation, m.handle, m.va, m.map_size, m.flags);
			}
			m_va_batch.clear();
			return 0;
		}
		if (rc == -EIO || rc == 0) {
			MappingPublicationFailed("indeterminate WinMap GPU completion");
		}
		char detail[160];
		std::snprintf(detail, sizeof(detail), "GPU batch refused at %u (%u/%u applied): %s; replaying via GEM_VA",
		              fail, done, n, std::strerror(-rc));
		WinNote(WinMap::kGpuOff, detail);
		m_win_gpu_off = true;
		// REPLACE and CLEAR are idempotent. Replay in original order, including
		// any partial prefix, so every change is covered by a checked fence.
		for (const auto& m: m_va_batch) {
			if (IssueGemVa(m.operation, m.handle, m.va, m.offset_in_bo, m.map_size, m.flags) != 0) {
				MappingPublicationFailed("WinMap GEM_VA replay");
			}
		}
		m_va_batch.clear();
		return 0;
	}

	// One legacy GEM_VA ioctl with the next timeline point, exactly as given (no pre-split, no batching).
	int IssueGemVa(uint32_t op, uint32_t handle, uint64_t vaddr, uint64_t offset_in_bo, uint64_t size,
	               uint32_t page_flags) const {
		// KYTY_AMM_STATS=1: GEM_VA ioctls by op (MAP 1, UNMAP 2, CLEAR 3, REPLACE 4), with the AMM's own stats.
		static const bool va_stats = [] {
			const char* e = std::getenv("KYTY_AMM_STATS");
			return e != nullptr && e[0] == '1';
		}();
		if (va_stats) {
			static std::atomic<uint64_t> by_op[5];
			static std::atomic<uint64_t> prt {0}, bo {0};
			static std::atomic<double>   since {0.0};
			by_op[op < 5 ? op : 0].fetch_add(1, std::memory_order_relaxed);
			(handle == 0 ? prt : bo).fetch_add(1, std::memory_order_relaxed);
			struct timespec ts;
			clock_gettime(CLOCK_MONOTONIC, &ts);
			const double now  = static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
			double       prev = since.load(std::memory_order_relaxed);
			if (prev == 0.0) {
				since.compare_exchange_strong(prev, now);
			} else if (now - prev >= 10.0 && since.compare_exchange_strong(prev, now)) {
				const double span = now - prev;
				static std::atomic<uint64_t> waits_prev {0}, u1_batches_prev {0}, u1_binds_prev {0};
				const uint64_t waits = m_va_waits.load(std::memory_order_relaxed);
				const uint64_t u1b   = m_u1_batches.load(std::memory_order_relaxed);
				const uint64_t u1n   = m_u1_binds.load(std::memory_order_relaxed);
				std::fprintf(stderr, "gem va stats: %.0f/s map, %.0f/s unmap, %.0f/s clear, %.0f/s replace; %.0f/s with no buffer (PRT/clear), %.0f/s to a buffer; page-table waits %.0f/s; u1 %.0f batches/s %.0f binds/s\n",
				             static_cast<double>(by_op[1].exchange(0)) / span, static_cast<double>(by_op[2].exchange(0)) / span,
				             static_cast<double>(by_op[3].exchange(0)) / span, static_cast<double>(by_op[4].exchange(0)) / span,
				             static_cast<double>(prt.exchange(0)) / span, static_cast<double>(bo.exchange(0)) / span,
				             static_cast<double>(waits - waits_prev.exchange(waits)) / span,
				             static_cast<double>(u1b - u1_batches_prev.exchange(u1b)) / span,
				             static_cast<double>(u1n - u1_binds_prev.exchange(u1n)) / span);
			}
		}
		GemVaTimeline v;
		std::memset(&v, 0, sizeof(v));
		v.handle       = handle;
		v.operation    = op;
		v.flags        = page_flags | (m_va_flag10 ? kVmExplicitSync : 0u);
		v.va_address   = vaddr;
		v.offset_in_bo = offset_in_bo;
		v.map_size     = size;
		uint64_t next_point = m_va_point;
		if (m_va_syncobj != 0) {
			next_point                = std::max(m_va_point, m_win_attempt) + 1;
			v.vm_timeline_syncobj_out = m_va_syncobj;
			v.vm_timeline_point       = next_point;
			m_va_recent[next_point % m_va_recent.size()] = {next_point, op, handle == m_dummy.handle ? 2u : handle != 0 ? 1u : 0u, size, 1};
		}
		if (m_va_trace != nullptr) {
			m_va_trace->push_back({op, handle, vaddr, size, page_flags});
		}
		const int r = Ioctl(m_va_syncobj != 0 ? static_cast<unsigned long>(DRM_IOW(DRM_COMMAND_BASE + DRM_AMDGPU_GEM_VA, GemVaTimeline))
		                                      : static_cast<unsigned long>(DRM_IOCTL_AMDGPU_GEM_VA),
		                    &v);
		if (r == 0) {
			m_va_issued.fetch_add(1, std::memory_order_release);
			if (m_va_syncobj != 0) {
				m_va_point = next_point;
			}
			TrackPrtPiecesUnlocked(op, handle, vaddr, size, page_flags);
		} else {
			std::fprintf(stderr, "GemBacking: GEM_VA op %u at 0x%llx (+0x%llx) failed: %s\n", op,
			             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size),
			             std::strerror(-r));
		}
		return r;
	}

	// The queued REPLACE and MAP ops as one GEM_VA2, its page-table update fence on the timeline (one point for all).
	int FlushVaBatch() const {
		if (m_va_batch.empty()) {
			return 0;
		}
		if (m_va_window >= 0) {
			return FlushWinBatch(static_cast<uint32_t>(std::exchange(m_va_window, -1)));
		}
		GemVa2 a;
		std::memset(&a, 0, sizeof(a));
		a.num_mappings    = static_cast<uint32_t>(m_va_batch.size());
		a.mappings        = reinterpret_cast<uintptr_t>(m_va_batch.data());
		uint32_t handle   = m_va_syncobj;
		uint64_t point    = 0;
		if (m_va_syncobj != 0) {
			point                 = std::max(m_va_point, m_win_attempt) + 1;
			a.num_syncobjs_out    = 1;
			a.syncobjs_out        = reinterpret_cast<uintptr_t>(&handle);
			a.timeline_points_out = reinterpret_cast<uintptr_t>(&point);
			uint64_t total        = 0;
			for (const auto& m: m_va_batch) {
				total += m.map_size;
			}
			const auto& last = m_va_batch.back();
			m_va_recent[point % m_va_recent.size()] = {point, last.operation,
			                                           last.handle == m_dummy.handle ? 2u : last.handle != 0 ? 1u : 0u, total,
			                                           static_cast<uint32_t>(m_va_batch.size())};
		}
		m_va2_ops += m_va_batch.size();
		m_va2_calls++;
		const int r = Ioctl(kIoctlGemVa2, &a);
		if ((m_va2_calls & 0xffffu) == 0) {
			std::fprintf(stderr, "GemBacking: GEM_VA2: %llu ops in %llu ioctls so far\n",
			             static_cast<unsigned long long>(m_va2_ops), static_cast<unsigned long long>(m_va2_calls));
		}
		if (r == 0) {
			m_va_issued.fetch_add(1, std::memory_order_release);
			if (m_va_syncobj != 0) {
				m_va_point = point;
			}
			for (const auto& m: m_va_batch) {
				TrackPrtPiecesUnlocked(m.operation, m.handle, m.va, m.map_size, m.flags);
			}
			m_va_batch.clear();
			return 0;
		}
		std::fprintf(stderr, "GemBacking: GEM_VA2 of %zu ops from 0x%llx (+0x%llx) failed: %s\n", m_va_batch.size(),
		             static_cast<unsigned long long>(m_va_batch.front().va),
		             static_cast<unsigned long long>(m_va_batch.front().map_size), std::strerror(-r));
		if (r == -EIO) {
			// Applied, but some page tables were not written: the VM no longer matches what the batch promised.
			// The kernel signalled the point; consume it and stop before anything can use these mappings.
			if (m_va_syncobj != 0) {
				m_va_point = point;
			}
			m_va_batch.clear();
			MappingPublicationFailed("GEM_VA2 batch applied but not completely written (-EIO)");
		}
		// Not applied (the kernel validates the whole batch first and leaves the point unsignalled): the same ops,
		// in order, one GEM_VA each, each with its own point. -EBUSY is the expected one (a replaced mapping that
		// needs implicit sync, or an evicted VM); -EOPNOTSUPP if amdgpu.bc250_va2 was switched off meanwhile.
		m_va2_replays++;
		std::vector<GemVaMapping> ops;
		ops.swap(m_va_batch);
		for (const auto& m: ops) {
			if (const int rc = IssueGemVa(m.operation, m.handle, m.va, m.offset_in_bo, m.map_size, m.flags); rc != 0) {
				return rc; // as a failed GEM_VA without GEM_VA2: the caller's mapping call fails closed
			}
		}
		return 0;
	}

	// U1+GEM_VA2: whether this thread holds its queued GEM_VA2 ops until EndBindBatch.
	[[nodiscard]] bool VaHeld() const {
		// Deferred binds bypass EndBindBatch publication. They need a real
		// timeline point at return, even if the worker has opened U1.
		return m_va2 && t_bind_batch.active && !(m_va_defer && WinActive());
	}

	void GemClose(uint32_t handle) const {
		struct drm_gem_close c;
		std::memset(&c, 0, sizeof(c));
		c.handle = handle;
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
		// Old UAPI headers name the final dword "pad". The ioctl layout is the same.
		struct MemoryPolicy {
			uint64_t alternate_aperture_base = 0, alternate_aperture_size = 0;
			uint32_t gpu_id, default_policy, alternate_policy, misc_process_flag = 0;
		};
		static_assert(sizeof(MemoryPolicy) == sizeof(kfd_ioctl_set_memory_policy_args));
		static_assert(offsetof(MemoryPolicy, misc_process_flag) == 28);
		MemoryPolicy policy {.gpu_id = m_kfd_gpu, .default_policy = KFD_IOC_CACHE_POLICY_COHERENT,
		                     .alternate_policy = KFD_IOC_CACHE_POLICY_COHERENT};
		constexpr uint32_t kAlignDword = 1u << 31;
		// An older kernel can return success while ignoring the flag.
		if (KernelDwordAlignmentWanted() && ::access("/sys/module/amdgpu/parameters/bc250_kfd_align_dword", F_OK) == 0) {
			policy.misc_process_flag = kAlignDword;
			m_kfd_dword_alignment = ::ioctl(m_kfd_fd, AMDKFD_IOC_SET_MEMORY_POLICY, &policy) == 0;
			if (m_kfd_dword_alignment) {
				std::fprintf(stderr, "GemBacking: per-process KFD DWORD alignment enabled\n");
			} else {
				std::fprintf(stderr, "GemBacking: KFD DWORD alignment refused (%s); retrying ordinary memory policy\n", std::strerror(errno));
			}
			policy.misc_process_flag = 0;
		}
		if (!m_kfd_dword_alignment && ::ioctl(m_kfd_fd, AMDKFD_IOC_SET_MEMORY_POLICY, &policy) != 0) {
			std::fprintf(stderr, "GemBacking: KFD SET_MEMORY_POLICY failed: %s\n", std::strerror(errno));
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
		if (r == 0 && (request == AMDKFD_IOC_MAP_MEMORY_TO_GPU || request == AMDKFD_IOC_UNMAP_MEMORY_FROM_GPU))
			m_va_issued.fetch_add(1, std::memory_order_release);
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
		*out      = bo;
		return true;
	}

	// A cached GTT buffer (TTM zeroes it) exported as a dma-buf for CPU mappings and Vulkan
	// presentation. Explicit sync matches CreateScanoutBo: native GPU work synchronizes with
	// the presenter through EOP flip markers and guest labels. Without EXPLICIT_SYNC, every
	// AMDGPU_CS listing the exported display blocks attaches an implicit write fence to their
	// dma_resv, forcing the Vulkan presenter's read of frame N's display buffer to stall behind
	// frame N+1's AMDGPU_CS. KYTY_NATIVE_GPU_EXPORT_EXPLICIT_SYNC=0 restores implicit sync.
	bool CreateBo(uint64_t size, Bo* out) const {
		if (m_kfd_memory) {
			return CreateKfdBo(size, out);
		}
		static const bool explicit_sync = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_EXPORT_EXPLICIT_SYNC");
			return v == nullptr || v[0] != '0';
		}();
		union drm_amdgpu_gem_create c;
		std::memset(&c, 0, sizeof(c));
		c.in.bo_size      = size;
		c.in.alignment    = 2ull * 1024 * 1024;
		c.in.domains      = AMDGPU_GEM_DOMAIN_GTT;
		c.in.domain_flags = explicit_sync ? AMDGPU_GEM_CREATE_EXPLICIT_SYNC : 0u;
		int r             = Ioctl(DRM_IOCTL_AMDGPU_GEM_CREATE, &c);
		if (r == -EINVAL && explicit_sync) {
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
        out->garlic_wc = wc;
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
	bool MapBoPiece(const Bo& bo, uint64_t bo_size, uint64_t inner, uint64_t len, int prot, void* dst) const {
		if (bo.dmabuf_fd >= 0) {
			return TimedMmap(dst, len, prot, MAP_SHARED | MAP_FIXED, bo.dmabuf_fd, static_cast<off_t>(inner)) == dst;
		}
		auto* whole =
		    static_cast<uint8_t*>(TimedMmap(nullptr, bo_size, prot, MAP_SHARED, m_drm_fd, static_cast<off_t>(bo.mmap_offset)));
		if (whole == MAP_FAILED) {
			return false;
		}
		const bool moved = TimedMremap(whole + inner, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, dst) == dst;
		if (inner != 0) {
			TimedMunmap(whole, inner);
		}
		if (inner + len < bo_size) {
			TimedMunmap(whole + inner + len, bo_size - inner - len);
		}
		if (!moved) {
			TimedMunmap(whole + inner, len);
		}
		return moved;
	}

	// The whole of `bo` read-write at an address of the kernel's choice, or nullptr.
	[[nodiscard]] uint8_t* MapBoWhole(const Bo& bo, uint64_t bo_size) const {
		void* p = TimedMmap(nullptr, bo_size, PROT_READ | PROT_WRITE, MAP_SHARED, bo.dmabuf_fd >= 0 ? bo.dmabuf_fd : m_drm_fd,
		                 static_cast<off_t>(bo.dmabuf_fd >= 0 ? 0 : bo.mmap_offset));
		return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
	}

	void DrainRetiredUnlocked(uint64_t flushed_changes) const {
		// Optional grace for flushed retirements; preserve the monotonic flush watermark.
		static const int64_t grace_ms = [] {
			const char* value = std::getenv("KYTY_NATIVE_GPU_RELEASE_GRACE_MS");
			return value ? std::clamp<int64_t>(std::strtoll(value, nullptr, 10), 0, 3600000) : int64_t{0};
		}();
		int64_t now_ms = 0;
		if (grace_ms > 0 || !m_retired_grace.empty()) {
			timespec now_ts {};
			clock_gettime(CLOCK_MONOTONIC, &now_ts);
			now_ms = int64_t(now_ts.tv_sec) * 1000 + now_ts.tv_nsec / 1000000;
		}
		std::erase_if(m_retired, [&](auto& r) {
			if (r.first > flushed_changes) return false;
			if (grace_ms > 0) m_retired_grace.push_back({now_ms + grace_ms, r.second});
			else CloseBo(r.second);
			return true;
		});
		std::erase_if(m_retired_grace, [&](auto& g) {
			if (g.deadline_ms > now_ms) return false;
			CloseBo(g.bo);
			return true;
		});
	}
	void RetireBoUnlocked(Bo& bo) const {
		if (!m_kfd_queues_used.load(std::memory_order_acquire)) {
			CloseBo(bo);
			return;
		}
		DrainRetiredUnlocked(m_last_flushed_va_changes.load(std::memory_order_acquire));
		m_retired.emplace_back(VaChanges(), bo);
		m_has_retired.store(true, std::memory_order_release);
		bo = Bo {};
	}
	void CloseBo(Bo& bo) const {
		if (bo.dmabuf_fd >= 0) {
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
			KfdIoctl(AMDKFD_IOC_UNMAP_MEMORY_FROM_GPU, &um);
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

	// Adds the view at `vaddr` to (or removes it from) the lists of the blocks its bytes lie in.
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

	// Records the view at `vaddr`, replacing one that starts there.
	void SetViewUnlocked(uint64_t vaddr, const View& view) {
		if (auto it = m_views.find(vaddr); it != m_views.end()) {
			IndexViewUnlocked(vaddr, it->second, false);
			it->second = view;
		} else {
			m_views.emplace(vaddr, view);
		}
		IndexViewUnlocked(vaddr, view, true);
	}

	// Forgets views in [vaddr, vaddr + size), keeping the parts of straddling views outside it.
	bool EraseViewsUnlocked(uint64_t vaddr, uint64_t size) {
		bool replaced = false;
		m_mapping_index.Erase(GpuMappingIndex::Kind::Direct, vaddr, vaddr + size);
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
			replaced |= view.gpu || view.replaced_gpu;
			IndexViewUnlocked(vs, view, false);
			it = m_views.erase(it);
			if (vs < vaddr) {
				keep.emplace_back(vs, View {vaddr - vs, view.offset, view.gpu, view.replaced_gpu});
			}
			if (end < ve) {
				keep.emplace_back(end, View {ve - end, view.offset + (end - vs), view.gpu, view.replaced_gpu});
			}
		}
		for (const auto& [at, view]: keep) {
			SetViewUnlocked(at, view);
		}
		return replaced;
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
		Block&         block = m_blocks[index];
		const uint64_t start = index * BlockSize();
		Bo             bo;
		const bool     wc = !exportable && !m_kfd_memory && AlwaysValidWanted() && GarlicWanted() &&
                            CoversRange(m_garlic, start, start + block.size) && !block.resident;
		if (!(exportable ? CreateBo(block.size, &bo) : CreateBlockBo(block.size, &bo, wc))) {
			return false;
		}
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
				TimedMunmap(bo_cpu, block.size);
			}
			std::fprintf(stderr, "GemBacking: CPU map of block %llu failed: %s\n",
			             static_cast<unsigned long long>(index), std::strerror(errno));
			CloseBo(bo);
			return false;
		}
		if (block.resident) {
			WinSettleBackingUnlocked(start, block.size);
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
		std::vector<uint64_t>   block_views;
		if (index < m_block_views.size()) {
			block_views = m_block_views[index];
			std::sort(block_views.begin(), block_views.end());
		}
		for (const uint64_t view_addr: block_views) {
			const auto view_it = m_views.find(view_addr);
			if (view_it == m_views.end()) {
				continue;
			}
			const View& view = view_it->second;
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
			TimedMunmap(bo_cpu, block.size);
			if (from_cpu != nullptr) {
				TimedMunmap(from_cpu, block.size);
			}
			CloseBo(bo);
			block.code = true;
			return false;
		}
		InvalidatePiecesUnlocked();
		RunOnMover(job.get());
		const bool moved = job->moved;
		if (!moved) {
			MappingPublicationFailed("CPU block promotion");
		}
		TimedMunmap(bo_cpu, block.size);
		// GPU mappings of the block's views now map the buffer instead of the dummy (or the old buffer).
		{
			VaBatch batch(*this);
			for (size_t i = 0; i < gpu_pieces.size(); i++) {
				if (VaReplace(bo, gpu_pieces[i].first, gpu_pieces[i].second, start + gpu_pieces[i].second, gpu_lengths[i]) != 0) {
					MappingPublicationFailed("GPU block promotion alias");
				}
			}
			if (batch.Flush() != 0) {
				MappingPublicationFailed("GPU block promotion batch");
			}
		}
		if (from_cpu != nullptr) {
			MarkVaStale(); // the GPU mappings moved from a buffer the GPU used
			TimedMunmap(from_cpu, block.size);
			const bool old_listed = !block.bo.always_valid;
			RetireBoUnlocked(block.bo);
			block.bo = bo;
			m_handles_gen.fetch_add(1, std::memory_order_release);
			if (old_listed || !bo.always_valid) m_listed_handles_gen.fetch_add(1, std::memory_order_release);
			if (!Common::QuietPlay()) std::fprintf(stderr, "GemBacking: block %llu moved to an exportable buffer\n", static_cast<unsigned long long>(index));
			return true;
		}
		::fallocate(m_mem_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(start),
		            static_cast<off_t>(block.size));
		block.bo       = bo;
		block.resident = true;
		m_handles_gen.fetch_add(1, std::memory_order_release);
		if (!bo.always_valid) m_listed_handles_gen.fetch_add(1, std::memory_order_release);
		if (index < m_block_resident_count) {
			m_block_resident[index].store(1, std::memory_order_release);
		}
		m_resident_bytes += block.size;
		m_touched_bytes += touched;
		if (!Common::QuietPlay()) std::fprintf(stderr, "GemBacking: block %llu resident (%llu KiB written by the CPU), %llu MiB of guest memory in GTT\n",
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
		const bool over_prt = PreSplitNetUnlocked(vaddr, size);
		if (VaOp(AMDGPU_VA_OP_REPLACE, u.handle, vaddr, 0, size, flags) != 0) {
			GemClose(u.handle);
			return false;
		}
		if (over_prt) {
			MarkVaStale(); // a KFD queue may hold the PRT translations (zeros) of the hole
		}
		m_external.emplace(vaddr, External {vaddr + size, u.handle, gpu_write});
		m_handles_gen.fetch_add(1, std::memory_order_release);
		if (u.handle != 0) m_listed_handles_gen.fetch_add(1, std::memory_order_release);
		pending.push_back({vaddr, vaddr + size, gpu_write});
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
	static bool PresplitExactWanted() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_NATIVE_GPU_PRESPLIT_EXACT");
			return v != nullptr && v[0] == '1';
		}();
		return on;
	}
	void TrackPrtPiecesUnlocked(uint32_t op, uint32_t handle, uint64_t vaddr, uint64_t size, uint32_t page_flags) const {
		if (size == 0 || (!PresplitExactWanted() && KfdFlushOnMapMode() != 3)) {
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
			m_prt_pieces.erase(start);
		}
		if ((op == AMDGPU_VA_OP_REPLACE || op == AMDGPU_VA_OP_MAP) && handle == 0 && (page_flags & AMDGPU_VM_PAGE_PRT) != 0) {
			m_prt_pieces[start] = end;
		}
	}
	// amdgpu.bc250_prt_remainder_huge=Y (MastaG kernel patch 0040/0039): a GEM_VA that splits a huge PDE writes
	// the kept part of the window again itself, so Kyty's kept-part remap is skipped unless forced on.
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
    // Only the running kernel's capability marker can authorize skipping the workaround.
    // Opt-in until the native compute/PRT interaction has been validated in gameplay.
    static bool KernelPrtRemainderWanted() {
        static const bool on = [] {
            const char* v = std::getenv("KYTY_NATIVE_GPU_KERNEL_PRT_REMAINDER");
            if (v == nullptr || v[0] != '1') return false;
            FILE* f = std::fopen("/sys/module/amdgpu/parameters/bc250_prt_remainder", "re");
            if (!f) return false;
            const int c = std::fgetc(f);
            std::fclose(f);
            return c == 'Y' || c == '1';
        }();
        return on;
    }
	int PreparePrtReplaceUnlocked(uint64_t start, uint64_t size) const {
		if (size == 0 || size > UINT64_MAX - start) {
			return -EINVAL;
		}
		// The PRT pieces are tracked when ops go out: GEM_VA2 ops still queued (held by a U1 batch) must go out
		// first, or the decision below would use the pieces as they were before them.
		if (!m_va_batch.empty()) {
			if (const int r = FlushVaBatch(); r != 0) {
				return r;
			}
		}
		const uint64_t end   = start + size;
		auto           first = m_prt_pieces.upper_bound(start);
		if (first != m_prt_pieces.begin() && std::prev(first)->second > start) {
			--first;
		}
		if (first == m_prt_pieces.end() || first->first >= end) {
			return 0;
		}
		const auto                                   last = std::prev(m_prt_pieces.lower_bound(end));
		std::array<std::pair<uint64_t, uint64_t>, 2> cuts {};
		size_t                                       count = 0;
		if (first->first < start) {
			cuts[count++] = {start, std::min(first->second, end)};
		}
		if (last->second > end && (last != first || count == 0)) {
			cuts[count++] = {std::max(start, last->first), end};
		}
        // Only skip explicit legacy GEM_VA pre-splits. Keep the existing tracker,
        // completion publication, error checks, fence and TLB synchronization.
        if (!m_va2 && KernelPrtRemainderWanted()) return 0;
		for (size_t i = 0; i < count; ++i) {
			const auto [lo, hi] = cuts[i];
			const int r         = VaOp(AMDGPU_VA_OP_REPLACE, 0, lo, 0, hi - lo, AMDGPU_VM_PAGE_PRT);
			if (r != 0) {
				return r;
			}
			m_net_presplits.fetch_add(1, std::memory_order_relaxed);
		}
		return 0;
	}
	bool PreSplitNetUnlocked(uint64_t vaddr, uint64_t size) const {
		bool hole = false;
		if (KfdFlushOnMapMode() == 3) {
			// Explicit apertures and unmaps can leave cached PRT translations outside the wider net.
			const auto next = m_prt_pieces.upper_bound(vaddr);
			hole = (next != m_prt_pieces.begin() && std::prev(next)->second > vaddr) ||
			       (next != m_prt_pieces.end() && next->first < vaddr + size);
		}
		if (!PrtNetOnUnlocked()) {
			return hole;
		}
		constexpr uint64_t kGiB = 1ull << 30u;
		ForEachPrtRangeUnlocked(vaddr, size, true, [&](uint64_t lo, uint64_t len) {
			ForEachGpuHoleUnlocked(lo, len, [&](uint64_t s, uint64_t l) {
				hole = true;
				if (!PrtNetSplit() || ((s | (s + l)) & (kGiB - 1)) == 0) {
					return;
				}
				if (PresplitExactWanted()) {
					// On GEM_VA2, pre-split straddling PRT pieces before the VaBatch begins; on GEM_VA,
					// VaOp calls PreparePrtReplaceUnlocked per piece.
					if (m_va2) {
						PreparePrtReplaceUnlocked(s, l);
					}
				} else {
					VaOp(AMDGPU_VA_OP_REPLACE, 0, s, 0, l, AMDGPU_VM_PAGE_PRT);
					m_net_presplits.fetch_add(1, std::memory_order_relaxed);
				}
			});
		});
		return hole;
	}

	void ClearExternalRangeUnlocked(uint64_t vaddr, uint64_t size, std::vector<GpuMappingIndex::Range>& pending) {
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
				m_mapping_index.Erase(GpuMappingIndex::Kind::External, it->first, it->second.end);
				const bool was_listed = it->second.handle != 0;
				overlapping.emplace_back(it->first, it->second);
				it = m_external.erase(it);
				m_handles_gen.fetch_add(1, std::memory_order_release);
				if (was_listed) m_listed_handles_gen.fetch_add(1, std::memory_order_release);
			} else {
				++it;
			}
		}

		for (const auto& [start, ext]: overlapping) {
			CloseExternal(start, ext);
			if (start < vaddr) {
				if (!RegisterExternalUnlocked(start, vaddr - start, ext.writable, pending)) {
					MappingPublicationFailed("external head reconstruction");
				}
			}
			if (end < ext.end) {
				if (!RegisterExternalUnlocked(end, ext.end - end, ext.writable, pending)) {
					MappingPublicationFailed("external tail reconstruction");
				}
			}
		}
		// A head may have observed the initial mark before the ioctls.
		if (!overlapping.empty()) MarkVaStale();
	}

	struct External {
		uint64_t end        = 0; // one past the last byte; start is the m_external key
		uint32_t handle     = 0; // the userptr GEM buffer; 0 for a KFD userptr buffer
		bool     writable   = false;
		uint64_t kfd_handle = 0;
	};

	void CloseExternal(uint64_t vaddr, const External& ext) const {
		if (ext.kfd_handle != 0) {
			struct kfd_ioctl_unmap_memory_from_gpu_args um {};
			um.handle               = ext.kfd_handle;
			um.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&m_kfd_gpu);
			um.n_devices            = 1;
			KfdIoctl(AMDKFD_IOC_UNMAP_MEMORY_FROM_GPU, &um);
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
		if (ext.handle != 0) {
			GemClose(ext.handle);
		}
	}

	int                           m_drm_fd = -1;
	uint32_t                      m_va_syncobj = 0;       // GEM_VA update fences (InitVaTimeline), 0 without
	mutable uint64_t              m_va_point   = 0;       // the last VaOp's timeline point
	mutable std::atomic<uint64_t> m_va_waits {0};         // WaitVaUpdates calls
	// U1 (BeginBindBatch/EndBindBatch): the binds of this thread whose fence wait is postponed to EndBindBatch.
	using BindBatchItem = GemBindBatchItem;
	static inline thread_local GemBindBatchState t_bind_batch;
	std::atomic<uint64_t>                     m_u1_batches {0};
	std::atomic<uint64_t>                     m_u1_binds {0};
	mutable std::atomic<uint32_t> m_va_slow {0};          // slow or failed ones logged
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
	bool                          m_va_explicit   = false;             // InitVaExplicit: unmaps sync explicitly (GEM_VA flag or GEM_VA2)
	bool                          m_va_flag10     = false;             // InitVaExplicit: GEM_VA takes AMDGPU_VM_EXPLICIT_SYNC
	bool                          m_va2           = false;             // InitVa2: REPLACE and MAP go out as GEM_VA2
	bool                          m_va_defer      = false;             // KYTY_NATIVE_GPU_VA_DEFER=1: BindView defers timeline wait
	mutable std::atomic<uint64_t> m_va_deferred {0};                   // latest deferred timeline point
	mutable std::atomic<uint64_t> m_va_landed {0};                     // latest confirmed landed timeline point
	mutable std::atomic<uint64_t> m_va_deferred_n {0};                 // deferred BindView count
	mutable std::atomic<uint64_t> m_va_kfd_wait_n {0};                 // WaitVaDeferred waits performed
	mutable std::atomic<uint64_t> m_va_kfd_timeouts {0};               // WaitVaDeferred timeouts
	mutable std::map<uint64_t, uint64_t> m_prt_pieces;                 // KYTY_NATIVE_GPU_PRESPLIT_EXACT kernel PRT tracking
	std::unique_ptr<WinMap::Windows> m_win_own;
	std::atomic<WinMap::Windows*>    m_win {nullptr};
	mutable std::mutex               m_win_cpu_lock;
	mutable std::atomic<int>         m_win_ejecting {0};
	std::array<std::atomic<uint64_t>, 3> m_win_views {};
	bool                             m_dmem_win_told_off = false;
	uint32_t                         m_dmem_win_budget_out = 0;
	mutable int64_t                  m_win_report_at = 0;
	mutable std::array<uint64_t, 5>  m_win_last {};
	mutable bool                     m_win_gpu_off = false;
	mutable int                      m_va_window = -1;
	mutable uint64_t                 m_win_attempt = 0;
	mutable std::vector<GemVaMapping> m_va_batch;                       // VaBatch's queued ops
	mutable int                   m_va_batch_depth = 0;                 // open VaBatch scopes
	mutable uint64_t              m_va2_ops   = 0;                      // ops and ioctls sent as GEM_VA2
	mutable uint64_t              m_va2_calls = 0;
	mutable uint64_t              m_va2_replays = 0;                    // rejected (not applied) batches re-sent as GEM_VA
	int                           m_mem_fd = -1;
	std::atomic<bool>             m_gfx_dword_alignment {false};
	bool                          m_kfd_dword_alignment = false;
	int                           m_kfd_fd  = -1; // KYTY_NATIVE_GPU_KFD_MEMORY: see InitKfd
	uint32_t                      m_kfd_gpu = 0;
	bool                          m_kfd_userptr = false; // KYTY_NATIVE_GPU_KFD_QUEUES: external ranges are KFD userptr buffers
	bool                          m_kfd_memory  = false; // blocks are KFD buffers (InitKfd)
	Bo                            m_tlb_bo;              // FlushKfdTlb's buffer
	mutable std::mutex            m_handles_mutex;       // m_last_handles
	mutable std::vector<uint32_t> m_last_handles;        // CreatedHandles' last list
	mutable std::atomic<uint64_t> m_handles_gen {1};
	mutable std::atomic<uint64_t> m_listed_handles_gen {0};
	mutable uint64_t m_last_handles_gen = 0; // m_handles_mutex
	mutable std::atomic<int>      m_live_flush {0};      // AMDGPU_VM_OP_BC250_FLUSH: 0 unknown, 1 on, -1 absent
	mutable std::atomic<uint32_t> m_lf_errors_logged {0};
	mutable std::atomic<bool>     m_flush_owed {false};  // AfterMap left the flush to the next KFD submission
	mutable std::atomic<uint64_t> m_kfd_flushed_changes {0}; // KfdFlushedChanges
	mutable std::atomic<uint64_t> m_va_issued {0};
	mutable std::atomic<uint64_t> m_va_changes {0};      // VaOp calls (FlushKfdTlb)
	mutable std::atomic<uint64_t> m_last_flushed_va_changes {0}; // highest VaChanges confirmed flushed on KFD
	mutable std::vector<std::pair<uint64_t, Bo>> m_retired; // (VaChanges when moved off, buffer): ReleaseRetired
	struct RetiredGrace { int64_t deadline_ms; Bo bo; };
	mutable std::vector<RetiredGrace> m_retired_grace;
	mutable std::atomic<bool>     m_has_retired {false};    // lock-free check for pending m_retired entries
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
	// For each block, the guest VAs of the views that map some of its bytes (IndexViewUnlocked), so promoting a
	// block visits its own views, not all of them: a title maps tens of thousands of views.
	std::vector<std::vector<uint64_t>> m_block_views;
	std::map<uint64_t, uint64_t>  m_coherent;  // backing ranges of coherent memory types: start -> end
	std::map<uint64_t, uint64_t>  m_garlic;    // backing ranges of GPU-only types (KYTY_NATIVE_GPU_GARLIC): start -> end
	std::atomic<uint64_t>         m_garlic_blocks {0};
	GpuMappingIndex               m_mapping_index; // read-only queries never acquire m_lock
	std::vector<Bo>               m_own;           // BindOwnBuffer's buffers, kept for the process's life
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
	mutable std::atomic<uint64_t> m_net_unmaps {0};        // unmaps that left PRT inside the net
	mutable std::atomic<uint64_t> m_kept_remaps {0};       // RemapKeptUnlocked's maps of kept parts
	std::vector<VaTraceOp>*       m_va_trace = nullptr;    // TraceVaOps
	std::atomic<bool>             m_map_overflow {false}; // a block with GPU access stayed out of map-time residency
	std::atomic<bool>             m_alloc_failed {false}; // PromoteBackingAtAlloc ran out of RAM: not the PS5 mode
	std::map<uint64_t, Carve>     m_carves;             // backing start -> display buffer carve; disjoint (CarveGuestRange)
	uint64_t                      m_carved_bytes = 0;   // their sizes summed (CarveBudget)
	uint64_t                      m_view_gen     = 0;   // monotonic generation for unlocked BindView publication
	mutable std::mutex            m_lock;     // guards blocks, views, m_external, the carves and the dummy
	uint64_t                      m_carved_gtt_bytes = 0; // the same for GTT carves (KYTY_PRESENT_IMPORT_GTT), same cap
};

} // namespace Libs::Graphics::NativeGpu

#endif // KYTY_GEM_BACKING_SUPPORTED

#endif // EMULATOR_SRC_GRAPHICS_NATIVE_GPU_GEMBACKING_H_
