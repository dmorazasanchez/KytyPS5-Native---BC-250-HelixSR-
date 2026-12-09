// CPU-only regression for U1+GEM_VA2 (K2 userspace): the real GemBacking with DRM ioctls replaced at link time
// (--wrap=ioctl, as NativeGpuMappingSyncTests). Checks the 56-byte GEM_VA2 encoding, ops held across a U1 bind batch
// and sent as one GEM_VA2 at EndBindBatch, ordering with another thread's ops, the replay of a refused batch (same
// ops, same order, one legacy GEM_VA and one point each, the refused point not consumed), abort on -EIO, the queue
// cap and point consumption. No kernel is involved.
#include "graphics/native_gpu/gemBacking.h"

#include <cstdarg>
#include <future>
#include <memory>
#include <mutex>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using Libs::Graphics::NativeGpu::GemBacking;

struct Event {
	char     kind; // '2' GEM_VA2 ioctl, 'v' legacy GEM_VA, 'w' timeline wait
	uint32_t op;
	uint64_t va;
	uint64_t size;
	uint64_t point;
	uint32_t count; // ops in a GEM_VA2
};
static std::mutex          g_mutex;
static std::vector<Event>  g_events;
static std::vector<Event>  g_va2_ops; // every op of every GEM_VA2, in order
static std::atomic<int>    g_va2_result {0};
static std::atomic<unsigned> g_bad_size {0};

static constexpr unsigned long kVa2Nr = DRM_COMMAND_BASE + 0x1B;

template <typename T>
static T At(const void* p, size_t off) {
	T v;
	std::memcpy(&v, static_cast<const char*>(p) + off, sizeof(v));
	return v;
}

extern "C" int __wrap_ioctl(int, unsigned long request, ...) {
	va_list args;
	va_start(args, request);
	void* a = va_arg(args, void*);
	va_end(args);
	std::lock_guard<std::mutex> lock(g_mutex);
	if (request == DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT) {
		const auto* w = static_cast<drm_syncobj_timeline_wait*>(a);
		g_events.push_back({'w', 0, 0, 0, *reinterpret_cast<const uint64_t*>(w->points), 0});
		return 0;
	}
	if (_IOC_NR(request) == kVa2Nr) {
		if (_IOC_SIZE(request) != 56 || _IOC_DIR(request) != _IOC_WRITE) {
			g_bad_size++;
		}
		const uint32_t n      = At<uint32_t>(a, 0);
		const auto*    maps   = reinterpret_cast<const char*>(At<uint64_t>(a, 8));
		const uint32_t nout   = At<uint32_t>(a, 20);
		const uint64_t points = At<uint64_t>(a, 48);
		const uint64_t point  = nout != 0 ? *reinterpret_cast<const uint64_t*>(points) : 0;
		g_events.push_back({'2', 0, 0, 0, point, n});
		const int r = g_va2_result.load();
		if (r == 0) {
			for (uint32_t i = 0; i < n; i++) {
				const char* m = maps + 40ull * i;
				g_va2_ops.push_back({'o', At<uint32_t>(m, 4), At<uint64_t>(m, 16), At<uint64_t>(m, 32), point, 0});
			}
			return 0;
		}
		errno = -r;
		return -1;
	}
	if (_IOC_NR(request) == DRM_COMMAND_BASE + DRM_AMDGPU_GEM_VA) {
		g_events.push_back({'v', At<uint32_t>(a, 8), At<uint64_t>(a, 16), At<uint64_t>(a, 32), At<uint64_t>(a, 40), 0});
		return 0;
	}
	return 0;
}

static void Check(bool ok, const char* message) {
	if (!ok) {
		std::fprintf(stderr, "NativeGpuK2Va2Tests: FAILED: %s\n", message);
		std::abort();
	}
}

namespace Libs::Graphics::NativeGpu {
struct GemBackingMappingTest {
	static std::unique_ptr<GemBacking> Make() {
		std::unique_ptr<GemBacking> g(new GemBacking);
		g->m_size   = GemBacking::BlockSize();
		g->m_mem_fd = ::memfd_create("k2-va2-test", MFD_CLOEXEC);
		Check(g->m_mem_fd >= 0 && ::ftruncate(g->m_mem_fd, static_cast<off_t>(g->m_size)) == 0, "memfd backing");
		g->m_blocks.resize(1);
		g->m_blocks[0].size = g->m_size;
		g->m_va_syncobj     = 1;
		g->m_va_flag10      = true;
		g->m_va_explicit    = true;
		g->m_va2            = true; // as InitVa2 sets it after a successful probe
		return g;
	}
	static uint64_t Point(const GemBacking& g) { return g.m_va_point; }
	static size_t   Queued(const GemBacking& g) { return g.m_va_batch.size(); }
	static int      Op(GemBacking& g, uint32_t op, uint64_t va, uint64_t size) {
        std::lock_guard<std::mutex> lock(g.m_lock);
        return g.VaOp(op, 0, va, 0, size, AMDGPU_VM_PAGE_PRT);
	}
	static uint64_t Replays(const GemBacking& g) { return g.m_va2_replays; }
	static constexpr unsigned long Va2Request() { return GemBacking::kIoctlGemVa2; }
};
} // namespace Libs::Graphics::NativeGpu
using Libs::Graphics::NativeGpu::GemBackingMappingTest;

static size_t Count(char kind) {
	std::lock_guard<std::mutex> lock(g_mutex);
	size_t n = 0;
	for (const auto& e: g_events) {
		n += e.kind == kind ? 1 : 0;
	}
	return n;
}
static void Reset() {
	std::lock_guard<std::mutex> lock(g_mutex);
	g_events.clear();
	g_va2_ops.clear();
}

int main() {
	// 1. Encoding: number 0x1B, write-only, 56 bytes (the request object itself, no over-read).
	constexpr unsigned long req = GemBackingMappingTest::Va2Request();
	Check(_IOC_NR(req) == kVa2Nr && _IOC_SIZE(req) == 56 && _IOC_DIR(req) == _IOC_WRITE, "GEM_VA2 ioctl encoding is 0x1B, IOW, 56 bytes");

	void* reservation = ::mmap(nullptr, 0x400000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	Check(reservation != MAP_FAILED, "reserve host views");
	const auto base = reinterpret_cast<uint64_t>(reservation);
	auto       gem  = GemBackingMappingTest::Make();
	const auto map  = [&](uint64_t off) { Check(gem->MapView(base + off, 0x4000, off, PROT_READ | PROT_WRITE), "MapView"); };

	// 2. Two binds in a U1 batch: nothing goes out until EndBindBatch, then one GEM_VA2 with both binds' ops, one
	//    point for the batch, one wait, both views published.
	{
		map(0x0000);
		map(0x4000);
		Reset();
		const uint64_t p0 = GemBackingMappingTest::Point(*gem);
		GemBacking::BeginBindBatch();
		const auto a = gem->BindViewResult(base + 0x0000, 0x4000, 0x0000);
		const auto b = gem->BindViewResult(base + 0x4000, 0x4000, 0x4000);
		Check(a.state == GemBacking::BindState::Batched && b.state == GemBacking::BindState::Batched, "held binds are Batched");
		Check(Count('2') == 0 && Count('v') == 0 && Count('w') == 0, "nothing issued or awaited while held");
		Check(GemBackingMappingTest::Queued(*gem) >= 2, "both binds' ops queued");
		Check(!gem->IsGpuRangeReady(base, 0x4000), "not published while held");
		Check(gem->EndBindBatch(), "EndBindBatch");
		Check(Count('2') == 1 && Count('v') == 0, "one GEM_VA2 for the batch, no legacy GEM_VA");
		Check(GemBackingMappingTest::Point(*gem) == p0 + 1, "one point consumed for the whole batch");
		Check(Count('w') == 1, "one wait");
		Check(g_va2_ops.size() >= 2 && g_va2_ops.front().va == base && g_va2_ops.back().va == base + 0x4000,
		      "ops in bind order");
		Check(gem->IsGpuRangeReady(base, 0x4000) && gem->IsGpuRangeReady(base + 0x4000, 0x4000), "published after EndBindBatch");
		Check(GemBackingMappingTest::Queued(*gem) == 0, "queue empty after EndBindBatch");
	}

	// 3. Another thread's op while ops are held: it sends them first, in order; EndBindBatch still waits and publishes.
	{
		map(0x8000);
		Reset();
		GemBacking::BeginBindBatch();
		Check(gem->BindViewResult(base + 0x8000, 0x4000, 0x8000).state == GemBacking::BindState::Batched, "held bind");
		auto other = std::async(std::launch::async, [&] {
			Check(!GemBacking::BindBatchOpen(), "the hold is per thread");
			return GemBackingMappingTest::Op(*gem, AMDGPU_VA_OP_REPLACE, base + 0x100000, 0x4000);
		});
		Check(other.get() == 0, "other thread's op");
		Check(Count('2') == 1 && g_va2_ops.size() >= 2 && g_va2_ops.front().va == base + 0x8000 &&
		          g_va2_ops.back().va == base + 0x100000,
		      "the other thread flushed the held op first, then its own, in one GEM_VA2");
		Check(gem->EndBindBatch() && Count('w') == 1 && gem->IsGpuRangeReady(base + 0x8000, 0x4000),
		      "EndBindBatch waits for the latest point and publishes");
	}

	// 4. A refused batch (-EBUSY: not applied): the same ops in order, one legacy GEM_VA each with consecutive
	//    points starting right after the last consumed one; the refused point is not consumed.
	{
		map(0xC000);
		map(0x10000);
		Reset();
		const uint64_t p0 = GemBackingMappingTest::Point(*gem);
		g_va2_result      = -EBUSY;
		GemBacking::BeginBindBatch();
		gem->BindViewResult(base + 0xC000, 0x4000, 0xC000);
		gem->BindViewResult(base + 0x10000, 0x4000, 0x10000);
		const size_t queued = GemBackingMappingTest::Queued(*gem);
		Check(gem->EndBindBatch(), "a refused batch is re-sent and the batch completes");
		g_va2_result = 0;
		std::vector<Event> legacy;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			for (const auto& e: g_events) {
				if (e.kind == 'v') {
					legacy.push_back(e);
				}
			}
		}
		Check(Count('2') == 1 && legacy.size() == queued, "every refused op re-sent once as GEM_VA");
		for (size_t i = 0; i < legacy.size(); i++) {
			Check(legacy[i].point == p0 + 1 + i, "consecutive points from the first unconsumed one");
		}
		Check(legacy.front().va == base + 0xC000 && legacy.back().va == base + 0x10000, "re-sent in the original order");
		Check(GemBackingMappingTest::Point(*gem) == p0 + queued, "points consumed by the re-sent ops only");
		Check(GemBackingMappingTest::Replays(*gem) == 1, "replay counted");
		Check(gem->IsGpuRangeReady(base + 0xC000, 0x4000) && gem->IsGpuRangeReady(base + 0x10000, 0x4000), "published");
	}

	// 5. Queue cap: held ops go out by themselves at 512.
	{
		Reset();
		GemBacking::BeginBindBatch();
		for (int i = 0; i < 600; i++) {
			Check(GemBackingMappingTest::Op(*gem, AMDGPU_VA_OP_REPLACE, base + 0x200000 + 0x1000ull * static_cast<uint64_t>(i), 0x1000) == 0, "queued op");
		}
		Check(Count('2') == 1 && GemBackingMappingTest::Queued(*gem) == 600 - 512, "flushed at 512 while held");
		Check(gem->EndBindBatch() && Count('2') == 2 && GemBackingMappingTest::Queued(*gem) == 0, "the rest at EndBindBatch");
	}

	// 6. -EIO (applied, not completely written): the process stops (fail closed), never continues or re-sends.
	{
		std::fflush(stderr);
		const pid_t pid = fork();
		if (pid == 0) {
			g_va2_result = -EIO;
			GemBacking::BeginBindBatch();
			GemBackingMappingTest::Op(*gem, AMDGPU_VA_OP_REPLACE, base + 0x300000, 0x1000);
			gem->EndBindBatch();
			_exit(0); // reached only if -EIO did not stop the process
		}
		int status = 0;
		waitpid(pid, &status, 0);
		Check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, "-EIO aborts");
	}

	Check(g_bad_size == 0, "every GEM_VA2 encoded with 56 bytes");
	std::fprintf(stderr, "NativeGpuK2Va2Tests: all cases passed\n");
	return 0;
}
