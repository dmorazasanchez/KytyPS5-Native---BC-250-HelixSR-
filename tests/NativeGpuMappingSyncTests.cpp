// CPU-only integration regression: exercise the real GemBacking mapping methods
// (including VA_DEFER=0/1, failure paths, alias retype, resident IB eligibility,
// and retired BO retention) with DRM ioctls replaced at link time.
#include "graphics/native_gpu/gemBacking.h"
#include "graphics/native_gpu/nativeSubmit.h"

#include <chrono>
#include <csignal>
#include <cstdarg>
#include <future>
#include <sys/resource.h>
#include <sys/wait.h>

using namespace std::chrono_literals;
using Libs::Graphics::NativeGpu::GemBacking;

static std::promise<void>     fence_entered, release_fence;
static auto                   fence_release = release_fence.get_future();
static std::atomic<bool>      block_fence {false};
static std::atomic<bool>      fail_fence {false};
static std::atomic<bool>      fail_va {false};
static std::atomic<bool>      fail_userptr {false};
static std::atomic<unsigned>  fence_calls {0};
static std::atomic<unsigned>  va_calls {0};
static std::atomic<unsigned>  gem_close_calls {0};
static std::atomic<uint64_t>  query_point {0};
static unsigned gfx_flushes = 0, kfd_flushes = 0;
static bool missing_live_flush = false;

extern "C" int __wrap_ioctl(int, unsigned long request, ...) {
	va_list args;
	va_start(args, request);
	void* argument = va_arg(args, void*);
	va_end(args);
	if (request == DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT) {
		++fence_calls;
		if (fail_fence.exchange(false)) {
			errno = ETIME;
			return -1;
		}
		if (block_fence.exchange(false)) {
			fence_entered.set_value();
			fence_release.wait();
		}
	} else if (request == DRM_IOCTL_AMDGPU_VM) {
		auto& vm = *static_cast<union drm_amdgpu_vm*>(argument);
		if (vm.in.op == GemBacking::kVmOpBc250Flush) {
			if (missing_live_flush) {
				errno = EINVAL;
				return -1;
			}
			const bool kfd = (vm.in.flags & 1u) != 0;
			++gfx_flushes;
			kfd_flushes += kfd;
			vm.out.flags = (kfd ? 0x01000000u : 0u) | 2u;
		}
	} else if (request == DRM_IOCTL_SYNCOBJ_QUERY) {
		auto* q = static_cast<drm_syncobj_timeline_array*>(argument);
		if (q != nullptr && q->points != 0 && q->count_handles > 0) {
			*reinterpret_cast<uint64_t*>(q->points) = query_point.load();
		}
	} else if (request == DRM_IOCTL_AMDGPU_GEM_USERPTR) {
		if (fail_userptr.exchange(false)) {
			errno = ENOMEM;
			return -1;
		}
		static uint32_t handle = 100;
		static_cast<drm_amdgpu_gem_userptr*>(argument)->handle = handle++;
	} else if (request == DRM_IOCTL_GEM_CLOSE) {
		++gem_close_calls;
	} else if (_IOC_NR(request) == DRM_COMMAND_BASE + DRM_AMDGPU_GEM_VA) {
		++va_calls;
		if (fail_va.exchange(false)) {
			errno = EINVAL;
			return -1;
		}
	}
	return 0;
}

static void Check(bool ok, const char* message) {
	if (!ok) {
		std::fprintf(stderr, "NativeGpuMappingSyncTests: FAILED: %s\n", message);
		std::abort();
	}
}

namespace Libs::Graphics::NativeGpu {
struct GemBackingMappingTest {
	static std::unique_ptr<GemBacking> Make(bool defer = false) {
		std::unique_ptr<GemBacking> g(new GemBacking);
		g->m_size   = GemBacking::BlockSize();
		g->m_mem_fd = ::memfd_create("mapping-sync-test", MFD_CLOEXEC);
		Check(g->m_mem_fd >= 0 && ::ftruncate(g->m_mem_fd, g->m_size) == 0, "memfd backing");
		g->m_blocks.resize(1);
		g->m_blocks[0].size = g->m_size;
		g->m_va_syncobj     = 1; // all DRM calls are intercepted by __wrap_ioctl
		g->m_va_flag10      = true;
		g->m_va_explicit    = true;
		g->m_va_defer       = defer;
		return g;
	}
	static void MakeResident(GemBacking& g) {
		auto& block        = g.m_blocks[0];
		block.resident     = true;
		block.bo.handle    = 501;
		block.bo.dmabuf_fd = ::dup(g.m_mem_fd);
		Check(block.bo.dmabuf_fd >= 0, "mock resident buffer fd");
	}
	static uint64_t VaPoint(const GemBacking& g) { return g.m_va_point; }
	static void CheckBusySource(GemBacking& g, uint64_t base) {
		std::lock_guard lock(g.m_lock);
		auto reader = std::async(std::launch::async, [&] { return g.IsDirectSourceResident(base, 0x4000); });
		Check(reader.wait_for(2s) == std::future_status::ready && !reader.get(),
		      "busy mapping writer never blocks direct eligibility");
	}
	static void CheckHandleSnapshot(GemBacking& g) {
		bool fresh = false;
		auto initial = g.CreatedHandles(&fresh);
		Check(fresh, "unlocked CreatedHandles is fresh");
		std::lock_guard lock(g.m_lock);
		auto reader = std::async(std::launch::async, [&] {
			bool f = true;
			auto h = g.CreatedHandles(&f);
			return std::make_pair(f, h.size());
		});
		if (!initial.empty()) {
			Check(reader.wait_for(2s) == std::future_status::ready, "cached handles without deadlock");
			auto [f, sz] = reader.get();
			Check(!f && sz == initial.size(), "cached handles marked non-fresh");
		}
	}
	static size_t RetiredCount(const GemBacking& g) {
		std::lock_guard lock(g.m_lock);
		return g.m_retired.size();
	}
	static void RetireMockBo(GemBacking& g, uint32_t handle) {
		std::lock_guard lock(g.m_lock);
		GemBacking::Bo bo {};
		bo.handle = handle;
		g.RetireBoUnlocked(bo);
	}
	static void CheckContendedReleaseDrainsLater(GemBacking& g) {
		g.SetKfdQueuesUsed();
		g.MarkVaStale();
		const uint64_t gen1 = g.VaChanges();
		RetireMockBo(g, 901);
		Check(RetiredCount(g) == 1, "mock BO retired under KFD");
		{
			std::lock_guard lock(g.m_lock);
			g.ReleaseRetired(gen1); // contended try_to_lock: records m_last_flushed_va_changes
		}
		Check(RetiredCount(g) == 1, "contended ReleaseRetired deferred drain");
		g.MarkVaStale();
		RetireMockBo(g, 902); // drains gen1 while retiring gen2
		Check(RetiredCount(g) == 1, "subsequent RetireBoUnlocked drained previously flushed BO");
		g.ReleaseRetired(g.VaChanges());
		Check(RetiredCount(g) == 0, "final ReleaseRetired drained all retired BOs");
	}
	static void CheckKfdFlushFailureDoesNotAdvance() {
		auto g = Make(true);
		g->SetKfdQueuesUsed();
		g->MarkVaStale();
		RetireMockBo(*g, 999);
		Check(RetiredCount(*g) == 1, "retired BO present before KFD flush");
		std::unique_ptr<NativeSubmitter> sub(new NativeSubmitter);
		sub->m_gem = g.get();
		int  flush_attempts = 0;
		bool flush_succeeds = false;
		sub->SetKfdTlbFlush([&] {
			++flush_attempts;
			return flush_succeeds;
		});
		// 1. Failed KFD TLB flush MUST fail submission, leave m_kfd_va_changes == 0, and retain BO.
		Check(!sub->PrepareKfdSubmission(true), "failed KFD TLB flush rejects submission");
		Check(flush_attempts == 1 && sub->m_kfd_va_changes == 0, "m_kfd_va_changes did not advance on failed flush");
		Check(RetiredCount(*g) == 1, "retired BO retained after failed KFD TLB flush");
		// 2. Subsequent retry MUST still attempt flush, succeed, advance m_kfd_va_changes, and free BO.
		flush_succeeds = true;
		Check(sub->PrepareKfdSubmission(true), "retried KFD TLB flush succeeds");
		Check(flush_attempts == 2 && sub->m_kfd_va_changes == g->VaChanges(),
		      "m_kfd_va_changes advanced only after successful KFD TLB flush");
		Check(RetiredCount(*g) == 0, "retired BO released after confirmed KFD TLB flush");
		// 3. No redundant flush when VaChanges unchanged.
		Check(sub->PrepareKfdSubmission(true), "unchanged VaChanges skips flush");
		Check(flush_attempts == 2, "no redundant flush when generation already confirmed");
		// 4. Failed WaitVaDeferred MUST block flush and reject submission.
		g->DeferVaPoint(42);
		g->MarkVaStale();
		std::atomic<uint64_t> upto {42};
		sub->SetVaUpto(&upto);
		fail_fence = true;
		Check(!sub->PrepareKfdSubmission(true), "failed WaitVaDeferred rejects KFD submission before flush");
		Check(flush_attempts == 2, "KFD TLB flush not attempted when deferred VA wait fails");
		Check(sub->PrepareKfdSubmission(true), "KFD submission succeeds once deferred VA lands");
		Check(flush_attempts == 3 && sub->m_kfd_va_changes == g->VaChanges(),
		      "KFD TLB flush runs and advances generation once deferred VA lands");
	}
};
} // namespace Libs::Graphics::NativeGpu

static void TestSelectiveFlush(uint64_t base) {
	using Libs::Graphics::NativeGpu::GemBackingMappingTest;
	using Libs::Graphics::NativeGpu::KfdBusy;
	auto gem = GemBackingMappingTest::Make();
	Check(GemBacking::KfdFlushOnMapMode() == 3, "mode 3 selected");
	Check(gem->MapView(base, 0x4000, 0, PROT_READ | PROT_WRITE) && gem->BindView(base, 0x4000, 0),
	      "fresh view bound");
	Check(fence_calls == 1 && gfx_flushes == 0, "fresh bind waits without live flush");
	Check(gem->BindView(base, 0x4000, 0), "existing view rebound");
	Check(gfx_flushes == 1 && kfd_flushes == 0 && fence_calls == 1, "idle rebind invalidates just GFX");
	gem->PayOwedFlush();
	Check(kfd_flushes == 1, "next KFD submit covers the deferred invalidate");
	KfdBusy::submitting++;
	GemBacking::BeginBindBatch();
	Check(gem->BindView(base, 0x4000, 0) && kfd_flushes == 1, "batched rebind has not flushed early");
	Check(gem->EndBindBatch() && kfd_flushes == 2, "stale batch flushes queued KFD after publication");
	Check(gem->UnbindView(base, 0x4000) && kfd_flushes == 3, "unmap flushes queued KFD");
	const uint64_t aperture = base + 0x20000;
	gem->SetPrtAperture(0, aperture, 0x4000);
	const unsigned before_aperture = kfd_flushes;
	Check(gem->MapView(aperture, 0x4000, 0, PROT_READ | PROT_WRITE) && gem->BindView(aperture, 0x4000, 0) &&
	          kfd_flushes == before_aperture + 1,
	      "first real view in a PRT aperture flushes queued KFD");
	KfdBusy::submitting--;

	auto unsupported = GemBackingMappingTest::Make();
	missing_live_flush = true;
	const unsigned before = fence_calls.load();
	Check(unsupported->BindView(base, 0x4000, 0) && unsupported->BindView(base, 0x4000, 0) &&
	          fence_calls == before + 2 && unsupported->IsGpuRangeReady(base, 0x4000),
	      "old kernel falls back to the timeline wait for the rebind");
	std::puts("NativeGpuMappingSyncTests: mode 3 passed");
}

int main(int argc, char** argv) {
	// The mock exercises Kyty's legacy kept-window repair, so ignore the host kernel's capability.
	Check(setenv("KYTY_NATIVE_GPU_KEPT_REMAP", "1", 1) == 0, "select mock kept-window repair");
	auto  gem = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make(false);
	void* reservation = ::mmap(nullptr, 0x400000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	Check(reservation != MAP_FAILED, "reserve host views");
	const auto base = reinterpret_cast<uint64_t>(reservation);
	if (argc == 2 && std::strcmp(argv[1], "--mode3") == 0) {
		Check(setenv("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP", "3", 1) == 0, "set mode 3");
		TestSelectiveFlush(base);
		return 0;
	}

	// 1. Standard synchronous bind + lock-free query concurrency while fence is held
	Check(gem->MapView(base, 0x2000, 0, PROT_READ | PROT_WRITE), "MapView");
	Check(gem->IsBacked(base) && gem->IsGpuMapped(base) && !gem->IsGpuWritable(base), "CPU view publication");
	Check(gem->BindView(base, 0x2000, 0), "first BindView");
	Check(gem->IsGpuWritable(base) && gem->IsGpuRangeReady(base, 0x2000) && fence_calls == 1,
	      "binding retains its fence wait");

	Check(gem->MapView(base + 0x4000, 0x2000, 0x4000, PROT_READ | PROT_WRITE), "second MapView");
	Check(gem->BindView(base + 0x4000, 0x2000, 0x4000), "second view initial bind");
	const uint64_t va_before_rebind = gem->VaChanges();
	block_fence = true;
	auto writer = std::async(std::launch::async, [&] { return gem->BindView(base + 0x4000, 0x2000, 0x4000); });
	Check(fence_entered.get_future().wait_for(2s) == std::future_status::ready, "writer reached fence");
	auto reader = std::async(std::launch::async, [&] {
		uint64_t lo = 0, hi = 0;
		Check(gem->IsGpuMapped(base) && gem->IsBacked(base), "mapping queries while backing lock is held");
		Check(gem->GpuWritableRange(base + 4, &lo, &hi) && lo == base && hi == base + 0x2000,
		      "writable range while backing lock is held");
		Check(!gem->IsGpuMapped(base + 0x4000), "pending bind not published early");
		Check(gem->VaChanges() == va_before_rebind, "KFD must not observe a new invalidation before the rebind fence");
	});
	Check(reader.wait_for(2s) == std::future_status::ready, "queries must finish before GPU fence is released");
	reader.get();
	release_fence.set_value();
	Check(writer.get() && fence_calls == 3, "one fence wait per bind");
	Check(gem->VaChanges() > va_before_rebind, "landed rebind publishes KFD invalidation");
	Check(gem->IsGpuWritable(base + 0x4000), "binding published after wait");

	// 2. Codex regression: BindView fence timeout (ETIME) MUST NOT return true or publish IsGpuWritable
	Check(gem->MapView(base + 0x8000, 0x4000, 0x8000, PROT_READ | PROT_WRITE), "MapView for timeout test");
	fail_fence = true;
	const auto timeout_res = gem->BindViewResult(base + 0x8000, 0x4000, 0x8000);
	Check(timeout_res.state == GemBacking::BindState::Pending && !timeout_res.Publishable(),
	      "timed-out BindViewResult stays Pending and not Publishable");
	Check(!gem->IsGpuWritable(base + 0x8000) && !gem->IsGpuRangeReady(base + 0x8000, 0x4000),
	      "timed-out BindView must not publish IsGpuWritable or IsGpuRangeReady");

	// An aperture view also needs its completion fence before publishing readiness.
	{
		auto prt = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make(false);
		const uint64_t aperture = base + 0x20000;
		prt->SetPrtAperture(0, aperture, 0x4000);
		Check(prt->MapView(aperture, 0x4000, 0x8000, PROT_READ | PROT_WRITE), "MapView in PRT aperture");
		fail_fence = true;
		const auto prt_result = prt->BindViewResult(aperture, 0x4000, 0x8000);
		Check(prt_result.state == GemBacking::BindState::Pending && !prt_result.Publishable() &&
		          !prt->IsGpuRangeReady(aperture, 0x4000),
		      "timed-out PRT aperture bind stays unpublishable");
	}

	// 3. Failed GEM_VA ioctl (-EINVAL) MUST NOT advance m_va_point or publish GPU readiness
	Check(gem->MapView(base + 0xC000, 0x4000, 0xC000, PROT_READ | PROT_WRITE), "MapView for GEM_VA rejection");
	const uint64_t point_before_fail = Libs::Graphics::NativeGpu::GemBackingMappingTest::VaPoint(*gem);
	fail_va = true;
	const auto reject_res = gem->BindViewResult(base + 0xC000, 0x4000, 0xC000);
	Check(reject_res.state == GemBacking::BindState::Indeterminate && !reject_res.Publishable(),
	      "rejected GEM_VA returns Indeterminate and not Publishable");
	Check(Libs::Graphics::NativeGpu::GemBackingMappingTest::VaPoint(*gem) == point_before_fail,
	      "rejected GEM_VA must not advance m_va_point");
	Check(!gem->IsGpuWritable(base + 0xC000), "rejected GEM_VA must not publish IsGpuWritable");

	// 4. Replacing an existing GPU view MUST advance VaChanges (MarkVaStale)
	const uint64_t va_changes_before = gem->VaChanges();
	Check(gem->BindView(base, 0x2000, 0), "rebind existing GPU view");
	Check(gem->VaChanges() > va_changes_before, "replacing existing GPU view marks VA stale for KFD");

	// 5. Partial unbind & external bindings
	const auto generation = gem->ViewsGeneration();
	Check(gem->UnbindView(base + 0x1000, 0x4000), "partial unbind");
	Check(gem->ViewsGeneration() > generation, "unbind invalidates query cache");
	Check(gem->IsGpuWritable(base) && !gem->IsGpuMapped(base + 0x1000) && !gem->IsGpuMapped(base + 0x4000) &&
	          gem->IsGpuWritable(base + 0x5000),
	      "unbound hole and surviving tails");

	Check(gem->BindExternal(base + 0x2000, 0x3000, true), "external bind");
	Check(gem->IsGpuWritable(base + 0x3000) && !gem->IsBacked(base + 0x3000), "external query");
	Check(gem->UnbindExternal(base + 0x3000, 0x1000), "external partial unbind");
	Check(gem->IsGpuWritable(base + 0x2000) && !gem->IsGpuMapped(base + 0x3000) && gem->IsGpuWritable(base + 0x4000),
	      "external surviving tails");
	Check(gem->BindExternal(base + 0x2000, 0x1000, false), "external protection replacement");
	Check(gem->IsGpuMapped(base + 0x2000) && !gem->IsGpuWritable(base + 0x2000), "external read-only protection");

	// 6. Contended ReleaseRetired drains cleanly without leaking BOs, and KFD flush failure stays fail-closed
	Libs::Graphics::NativeGpu::GemBackingMappingTest::CheckContendedReleaseDrainsLater(*gem);
	Libs::Graphics::NativeGpu::GemBackingMappingTest::CheckKfdFlushFailureDoesNotAdvance();
	gem.reset();

	// 7. VA_DEFER=1 path: BindView defers wait, IsGpuRangeReady stays false until timeline confirms
	auto defer_gem = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make(true);
	Check(defer_gem->MapView(base, 0x4000, 0, PROT_READ | PROT_WRITE), "VA_DEFER MapView");
	const unsigned fences_before_defer = fence_calls.load();
	query_point = 0;
	const auto defer_res = defer_gem->BindViewResult(base, 0x4000, 0);
	Check(defer_res.state == GemBacking::BindState::Pending && defer_res.deferred && defer_res.Publishable(),
	      "VA_DEFER=1 BindViewResult returns Pending+deferred+Publishable");
	Check(fence_calls.load() == fences_before_defer, "VA_DEFER=1 skips synchronous wait in BindView");
	Check(defer_gem->IsGpuWritable(base), "VA_DEFER=1 publishes writable metadata");
	Check(!defer_gem->IsGpuRangeReady(base, 0x4000), "VA_DEFER=1 range is not ready before timeline lands");
	defer_gem->RefreshVaCompletion();
	Check(!defer_gem->IsGpuRangeReady(base, 0x4000), "VA_DEFER=1 still not ready when query_point == 0");
	query_point = defer_res.point;
	defer_gem->RefreshVaCompletion();
	Check(defer_gem->IsGpuRangeReady(base, 0x4000), "VA_DEFER=1 range becomes ready after timeline confirms");
	// Also test WaitVaDeferred failure path
	Check(defer_gem->MapView(base + 0x4000, 0x4000, 0x4000, PROT_READ | PROT_WRITE), "VA_DEFER second MapView");
	const auto defer_res2 = defer_gem->BindViewResult(base + 0x4000, 0x4000, 0x4000);
	Check(defer_res2.deferred && defer_res2.point > defer_res.point, "VA_DEFER second point");
	fail_fence = true;
	Check(!defer_gem->WaitVaDeferred(defer_res2.point), "WaitVaDeferred returns false on fence timeout");
	Check(!defer_gem->IsGpuRangeReady(base + 0x4000, 0x4000), "timed-out WaitVaDeferred does not mark range ready");
	Check(defer_gem->WaitVaDeferred(defer_res2.point), "WaitVaDeferred succeeds on retry");
	Check(defer_gem->IsGpuRangeReady(base + 0x4000, 0x4000), "range ready after WaitVaDeferred retry");
	defer_gem.reset();

	// A coalesced wait must not publish readiness or invalidate KFD ahead of the fence.
	{
		auto g = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make();
		Check(g->MapView(base, 0x4000, 0, PROT_READ | PROT_WRITE) && g->BindView(base, 0x4000, 0),
		      "existing direct view before coalesced rebind");
		const auto waits = fence_calls.load();
		const auto changes = g->VaChanges();
		GemBacking::DeferVaSync scope(g.get());
		const auto rebound = g->BindViewResult(base, 0x4000, 0x4000);
		Check(rebound.state == GemBacking::BindState::Batched && rebound.Publishable(),
		      "coalesced direct bind records its fence");
		Check(!g->IsGpuRangeReady(base, 0x4000) && g->VaChanges() == changes,
		      "coalesced rebind remains pending");
		Check(g->BindExternal(base + 0x10000, 0x1000, true), "external bind in the same scope");
		Check(!g->IsGpuRangeReady(base + 0x10000, 0x1000), "coalesced external bind remains pending");
		Check(fence_calls == waits, "no fences waited before coalesced scope flush");
		const auto changes_before_fence = g->VaChanges(); // external cleanup already bumps this
		scope.Flush();
		Check(fence_calls == waits + 1 && g->VaChanges() == changes_before_fence + 1,
		      "one fence wait followed by invalidation");
		Check(g->IsGpuRangeReady(base, 0x4000) && g->IsGpuRangeReady(base + 0x10000, 0x1000),
		      "coalesced fence makes both mappings ready");
	}

	// 8. Resident direct-source eligibility & RetypeView alias propagation
	auto res_gem = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make(false);
	Check(res_gem->MapView(base, 0x4000, 0, PROT_READ | PROT_WRITE) && res_gem->BindView(base, 0x4000, 0),
	      "dummy view bound");
	Check(res_gem->IsGpuRangeReady(base, 0x4000) && !res_gem->IsDirectSourceResident(base, 0x4000),
	      "dummy BO is addressable but not resident direct source");
	res_gem.reset();

	res_gem = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make(false);
	Libs::Graphics::NativeGpu::GemBackingMappingTest::MakeResident(*res_gem);
	const uint64_t alias_a = base;
	const uint64_t alias_b = base + 0x10000;
	Check(res_gem->MapView(alias_a, 0x4000, 0, PROT_READ | PROT_WRITE) && res_gem->BindView(alias_a, 0x4000, 0),
	      "resident alias A bound");
	Check(res_gem->MapView(alias_b, 0x4000, 0, PROT_READ | PROT_WRITE) && res_gem->BindView(alias_b, 0x4000, 0),
	      "resident alias B bound");
	*reinterpret_cast<uint32_t*>(alias_a) = 0x10203040u;
	Check(*reinterpret_cast<uint32_t*>(alias_b) == 0x10203040u &&
	          res_gem->IsDirectSourceResident(alias_a, 0x4000) && res_gem->IsDirectSourceResident(alias_b, 0x4000),
	      "resident aliases share storage and are direct-source eligible");
	Check(!res_gem->IsDirectSourceResident(alias_a, 0x5000), "unmapped hole rejected");
	Libs::Graphics::NativeGpu::GemBackingMappingTest::CheckBusySource(*res_gem, alias_a);
	Libs::Graphics::NativeGpu::GemBackingMappingTest::CheckHandleSnapshot(*res_gem);
	// RetypeView on alias A must rebind BOTH alias A and alias B (2 VA ops)
	const unsigned va_before_retype = va_calls.load();
	res_gem->RetypeView(alias_a, 0x4000, 0, 12); // coherent type 12
	Check(va_calls.load() >= va_before_retype + 2, "RetypeView rebinds all GPU-mapped aliases");
	Check(res_gem->UnbindView(alias_a, 0x4000) && !res_gem->IsDirectSourceResident(alias_a, 0x4000) &&
	          res_gem->IsDirectSourceResident(alias_b, 0x4000),
	      "unbinding one alias leaves other alias intact");
	res_gem.reset();

	// 9. Fail-closed checks for irreversible partial mutations (isolated via fork)
	const auto aborts = [&](auto fn, const char* why) {
		const pid_t pid = ::fork();
		Check(pid >= 0, "fork");
		if (pid == 0) {
			struct rlimit rl {0, 0};
			::setrlimit(RLIMIT_CORE, &rl);
			fn();
			_exit(0);
		}
		int status = 0;
		Check(::waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, why);
	};
	aborts(
	    [&] {
		    auto g = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make(false);
		    fail_fence = true;
		    g->BindExternal(base, 0x4000, true);
	    },
	    "external bind timeout fails closed");
	aborts(
	    [&] {
		    auto g = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make(false);
		    Check(g->BindExternal(base, 0x4000, true), "external bind before survivor timeout");
		    fail_fence = true;
		    g->UnbindExternal(base + 0x1000, 0x1000);
	    },
	    "external survivor fence timeout fails closed");
	aborts(
	    [&] {
		    auto g = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make(false);
		    Check(g->BindExternal(base, 0x4000, true), "external bind before failed reconstruction");
		    fail_userptr = true;
		    g->UnbindExternal(base + 0x1000, 0x1000);
	    },
	    "external survivor allocation failure fails closed");
	aborts(
	    [&] {
		    auto g = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make(false);
		    const uint64_t aligned = (base + 0x1fffff) & ~0x1fffffull;
		    Check(g->MapView(aligned, 0x200000, 0, PROT_READ | PROT_WRITE) && g->BindView(aligned, 0x200000, 0),
		          "whole huge view");
		    fail_va = true;
		    g->UnbindView(aligned + 0x10000, 0x4000);
	    },
	    "kept-window repair failure fails closed");

	::munmap(reservation, 0x400000);
	std::puts("NativeGpuMappingSyncTests: passed (VA_DEFER=0/1, timeouts, rejections, aliases, fail-closed)");
}
