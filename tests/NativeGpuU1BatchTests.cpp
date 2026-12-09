// CPU-only regression for U1 (GemBacking::BeginBindBatch/EndBindBatch): the real GemBacking mapping methods with
// DRM ioctls replaced at link time (--wrap=ioctl, as NativeGpuMappingSyncTests).
#include "graphics/native_gpu/gemBacking.h"

#include <chrono>
#include <cstdarg>
#include <future>
#include <memory>
#include <sys/mman.h>

using Libs::Graphics::NativeGpu::GemBacking;

static std::atomic<bool>     fail_fence {false};
static std::atomic<unsigned> fence_calls {0};
static std::atomic<unsigned> va_calls {0};

extern "C" int __wrap_ioctl(int, unsigned long request, ...) {
	if (request == DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT) {
		++fence_calls;
		if (fail_fence.exchange(false)) {
			errno = ETIME;
			return -1;
		}
	} else if (_IOC_NR(request) == DRM_COMMAND_BASE + DRM_AMDGPU_GEM_VA) {
		++va_calls;
	}
	return 0;
}

static void Check(bool ok, const char* message) {
	if (!ok) {
		std::fprintf(stderr, "NativeGpuU1BatchTests: FAILED: %s\n", message);
		std::abort();
	}
}

namespace Libs::Graphics::NativeGpu {
struct GemBackingMappingTest {
	static std::unique_ptr<GemBacking> Make(bool defer) {
		std::unique_ptr<GemBacking> g(new GemBacking);
		g->m_size   = GemBacking::BlockSize();
		g->m_mem_fd = ::memfd_create("u1-batch-test", MFD_CLOEXEC);
		Check(g->m_mem_fd >= 0 && ::ftruncate(g->m_mem_fd, static_cast<off_t>(g->m_size)) == 0, "memfd backing");
		g->m_blocks.resize(1);
		g->m_blocks[0].size = g->m_size;
		g->m_va_syncobj     = 1;
		g->m_va_flag10      = true;
		g->m_va_explicit    = true;
		g->m_va_defer       = defer;
		return g;
	}
	static uint64_t Point(const GemBacking& g) { return g.m_va_point; }
};
} // namespace Libs::Graphics::NativeGpu
using Libs::Graphics::NativeGpu::GemBackingMappingTest;

int main() {
	void* reservation = ::mmap(nullptr, 0x400000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	Check(reservation != MAP_FAILED, "reserve host views");
	const auto base = reinterpret_cast<uint64_t>(reservation);
	auto       gem  = GemBackingMappingTest::Make(false);
	const auto map  = [&](uint64_t off) { Check(gem->MapView(base + off, 0x4000, off, PROT_READ | PROT_WRITE), "MapView"); };

	// 1. Empty batch: no wait.
	{
		const unsigned f0 = fence_calls;
		GemBacking::BeginBindBatch();
		Check(GemBacking::BindBatchOpen(), "batch open");
		Check(gem->EndBindBatch() && fence_calls == f0 && !GemBacking::BindBatchOpen(), "empty batch: no wait, closed");
	}

	// 2. Two binds: no wait each, nothing published until EndBindBatch, then exactly one wait for the last point.
	{
		map(0x0000);
		map(0x4000);
		const unsigned f0 = fence_calls, v0 = va_calls;
		GemBacking::BeginBindBatch();
		const auto a = gem->BindViewResult(base + 0x0000, 0x4000, 0x0000);
		const auto b = gem->BindViewResult(base + 0x4000, 0x4000, 0x4000);
		Check(a.state == GemBacking::BindState::Batched && b.state == GemBacking::BindState::Batched, "binds are Batched");
		Check(a.Publishable() && b.Publishable() && !a.deferred, "Batched is publishable to the AMM caller, not deferred");
		Check(b.point > a.point && b.point == GemBackingMappingTest::Point(*gem), "points ordered, batch holds the last");
		Check(fence_calls == f0 && va_calls > v0, "GEM_VAs issued, no fence wait inside the batch");
		Check(!gem->IsGpuRangeReady(base, 0x4000) && !gem->IsGpuRangeReady(base + 0x4000, 0x4000),
		      "batched binds are not published before EndBindBatch");
		Check(!gem->IsGpuWritable(base), "no writable publication before EndBindBatch");
		// Another thread (no batch open there) binds synchronously as before.
		auto other = std::async(std::launch::async, [&] {
			Check(!GemBacking::BindBatchOpen(), "batch is per thread");
			Check(gem->MapView(base + 0x8000, 0x4000, 0x8000, PROT_READ | PROT_WRITE), "MapView other thread");
			return gem->BindViewResult(base + 0x8000, 0x4000, 0x8000).state;
		});
		Check(other.get() == GemBacking::BindState::Ready, "other thread's bind is Ready (waited itself)");
		const unsigned f1 = fence_calls;
		Check(gem->EndBindBatch(), "EndBindBatch lands");
		Check(fence_calls == f1 + 1, "one fence wait for the whole batch");
		Check(gem->IsGpuRangeReady(base, 0x4000) && gem->IsGpuRangeReady(base + 0x4000, 0x4000) && gem->IsGpuWritable(base + 0x4000),
		      "batched binds published after EndBindBatch");
		Check(gem->U1Batches() == 1 && gem->U1Binds() == 2, "U1 counters");
	}

	// 3. A view rebound (newer generation) or unbound before EndBindBatch keeps the newer state.
	{
		map(0xC000);
		map(0x10000);
		GemBacking::BeginBindBatch();
		Check(gem->BindViewResult(base + 0xC000, 0x4000, 0xC000).state == GemBacking::BindState::Batched, "C batched");
		Check(gem->BindViewResult(base + 0x10000, 0x4000, 0x10000).state == GemBacking::BindState::Batched, "D batched");
		Check(gem->UnbindView(base + 0x10000, 0x4000), "unbind D inside the batch (no wait)");
		auto rebind = std::async(std::launch::async, [&] { return gem->BindViewResult(base + 0xC000, 0x4000, 0xC000).state; });
		Check(rebind.get() == GemBacking::BindState::Ready, "C rebound synchronously by another thread");
		Check(gem->IsGpuRangeReady(base + 0xC000, 0x4000), "C ready from the newer bind");
		Check(gem->EndBindBatch(), "EndBindBatch");
		Check(gem->IsGpuRangeReady(base + 0xC000, 0x4000), "C still ready (newer generation kept)");
		Check(!gem->IsGpuMapped(base + 0x10000) && !gem->IsGpuRangeReady(base + 0x10000, 0x4000),
		      "unbound D is not resurrected by EndBindBatch");
	}

	// 4. Fence timeout: EndBindBatch fails closed, nothing published, views not GPU-ready.
	{
		map(0x14000);
		GemBacking::BeginBindBatch();
		Check(gem->BindViewResult(base + 0x14000, 0x4000, 0x14000).state == GemBacking::BindState::Batched, "E batched");
		fail_fence = true;
		Check(!gem->EndBindBatch(), "EndBindBatch reports the timeout");
		Check(!gem->IsGpuRangeReady(base + 0x14000, 0x4000) && !gem->IsGpuWritable(base + 0x14000),
		      "timed-out batch publishes nothing");
	}

	// 5. VA_DEFER=1: binds keep the deferred protocol and are never batched.
	{
		auto       d  = GemBackingMappingTest::Make(true);
		const unsigned f0 = fence_calls;
		Check(d->MapView(base + 0x20000, 0x4000, 0x20000 % GemBacking::BlockSize(), PROT_READ | PROT_WRITE), "defer MapView");
		GemBacking::BeginBindBatch();
		const auto r = d->BindViewResult(base + 0x20000, 0x4000, 0x20000 % GemBacking::BlockSize());
		Check(r.state == GemBacking::BindState::Pending && r.deferred, "VA_DEFER=1 stays Pending+deferred under a batch");
		Check(d->EndBindBatch() && fence_calls == f0, "VA_DEFER=1 batch is empty: no wait");
	}

	std::fprintf(stderr, "NativeGpuU1BatchTests: all cases passed\n");
	return 0;
}
