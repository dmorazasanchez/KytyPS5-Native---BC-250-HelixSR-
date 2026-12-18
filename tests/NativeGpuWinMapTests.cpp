// CPU-only integration regression. Link with -Wl,--wrap=ioctl, as in NativeGpuMappingSyncTests.
// A private memfd stands in for the render node. No device or kernel parameters are used.
#include "graphics/native_gpu/gemBacking.h"

#include <cstdarg>
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>

namespace WM = Libs::Graphics::NativeGpu::WinMap;
namespace U = WM::Uapi;
using Libs::Graphics::NativeGpu::GemBacking;
using Libs::Graphics::NativeGpu::KfdBusy;
constexpr uint64_t kPage = 0x4000;
constexpr uint64_t kSize = 16 * kPage;
constexpr int kRW = PROT_READ | PROT_WRITE;

static void Check(bool ok, const char* message) {
	if (!ok) {
		std::fprintf(stderr, "NativeGpuWinMapTests: FAILED: %s\n", message);
		::_exit(1);
	}
}

static struct {
	bool enabled = true, fail_wait = false, fail_cpu = false, fail_replay = false;
	int gpu_error = 0;
	uint32_t query = 0, created = 0, destroyed = 0, closes = 0, kfd = 0;
	uint64_t last_point = 0, waited = 0;
	std::string order;
	std::vector<U::Op> gpu;
} mock;

extern "C" int __wrap_ioctl(int fd, unsigned long request, ...) {
	va_list args;
	va_start(args, request);
	void* arg = va_arg(args, void*);
	va_end(args);
	if (request == U::Request()) {
		auto& a = *static_cast<U::Args*>(arg);
		if (a.op == U::kOpQuery) {
			mock.query++;
			a.u.query = {1, mock.enabled ? 1u : 0u, 16, 8, kSize, 0, {}};
			return 0;
		}
		if (a.op == U::kOpCreate) {
			a.u.create.window = ++mock.created;
			return 0;
		}
		if (a.op == U::kOpDestroy) {
			Check(mock.closes == 0, "window lifetime exceeded BO lifetime");
			mock.destroyed++;
			return 0;
		}
		Check(a.op == U::kOpBatch, "unexpected window ioctl");
		auto& b = a.u.batch;
		const auto* ops = reinterpret_cast<const U::Op*>(b.ops);
		if ((ops->flags & U::kSkipCpu) != 0) {
			Check(b.vm_timeline_syncobj_out == 1 && b.vm_timeline_point > mock.last_point, "GPU fence missing or reused");
			mock.last_point = b.vm_timeline_point;
			mock.order += 'g';
			mock.gpu.assign(ops, ops + b.num_ops);
			if (mock.gpu_error) {
				b.ops_done = b.fail_index = b.num_ops - 1;
				errno = std::exchange(mock.gpu_error, 0);
				return -1;
			}
		} else {
			Check(!b.vm_timeline_syncobj_out, "CPU op advanced GPU timeline");
			mock.order += 'c';
			if (std::exchange(mock.fail_cpu, false)) {
				errno = ENOSPC;
				return -1;
			}
			for (uint32_t i = 0; i < b.num_ops; ++i) {
				const auto& op = ops[i];
				Check((op.flags & U::kSkipGpu) != 0, "CPU op affects GPU");
				void* at = reinterpret_cast<void*>(op.va);
				const bool map = op.op == U::kMap;
				Check(::mmap(at, op.size, WM::HostProt(op.flags), MAP_FIXED | (map ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS),
				             map ? fd : -1, op.offset) == at, "mock CPU map");
			}
		}
		b.ops_done = b.num_ops;
	} else if (request == DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT) {
		mock.order += 'w';
		mock.waited = *reinterpret_cast<uint64_t*>(static_cast<drm_syncobj_timeline_wait*>(arg)->points);
		if (std::exchange(mock.fail_wait, false)) {
			errno = ETIME;
			return -1;
		}
	} else if (request == DRM_IOCTL_AMDGPU_VM) {
		auto& vm = *static_cast<union drm_amdgpu_vm*>(arg);
		if (vm.in.flags & 1u) {
			mock.kfd++;
		}
		mock.order += 'f';
		vm.out.flags = 0x10001;
	} else if (_IOC_NR(request) == DRM_COMMAND_BASE + DRM_AMDGPU_GEM_VA) {
		mock.order += 'v';
		uint64_t point;
		std::memcpy(&point, static_cast<char*>(arg) + 40, sizeof(point));
		Check(point > mock.last_point, "replay fence reused");
		mock.last_point = point;
		if (mock.fail_replay) {
			errno = EINVAL;
			return -1;
		}
	} else if (_IOC_NR(request) == DRM_COMMAND_BASE + 0x1B) {
		mock.order += '2';
	} else if (request == DRM_IOCTL_GEM_CLOSE) {
		mock.closes++;
	} else {
		Check(request == DRM_IOCTL_SYNCOBJ_QUERY, "unexpected ioctl");
	}
	return 0;
}

namespace Libs::Graphics::NativeGpu {
struct GemBackingMappingTest {
	static std::unique_ptr<GemBacking> Make() {
		std::unique_ptr<GemBacking> g(new GemBacking);
		g->m_size = GemBacking::BlockSize();
		g->m_drm_fd = ::memfd_create("winmap-test", MFD_CLOEXEC);
		Check(g->m_drm_fd >= 0 && ::ftruncate(g->m_drm_fd, g->m_size) == 0, "mock render node");
		g->m_blocks.resize(1);
		g->m_block_views.resize(1);
		auto& block = g->m_blocks.front();
		block.size = g->m_size;
		block.resident = block.bo.always_valid = true;
		block.bo.handle = 77;
		g->NoteAlwaysValidHandle(block.bo.handle, true);
		g->m_va_syncobj = 1;
		g->m_va_flag10 = g->m_va_explicit = true;
		return g;
	}
	static void Cpu(GemBacking& g, uint64_t base) {
		Check(g.EnableWindows(base, kSize), "open AMM");
		auto& w = g.Win()->At(0);
		Check(w.cpu && g.MapView(base, kPage, 0, kRW), "CPU map");
		auto* data = reinterpret_cast<uint32_t*>(base);
		*data = 0x1234;
		Check(g.WinCpuProtect(base, kPage, PROT_NONE) == 1, "protect");
		// A single backing piece straddles the window and an ordinary mapping.
		// Only the latter needs the DRM offset. Misalign it to fail after the first part.
		g.m_blocks[0].bo.mmap_offset = 1;
		const auto edge = base + kSize - kPage;
		Check(!g.MapView(edge, kPage * 2, kPage, kRW), "forced gap mmap failure");
		Check(w.pieces.Size() == 1 && w.cpu_ops.empty() && !g.IsBacked(edge), "rollback left stale pieces");
		g.m_blocks[0].bo.mmap_offset = 0;
		mock.fail_cpu = true;
		Check(g.MapView(base + kPage, kPage, kPage, kRW) && !w.cpu && w.pieces.Size() == 0, "refused CPU batch ejects");
		Check(g.WinFaultRetry(base) && !g.WinFaultRetry(base), "bounded fault retry");
		Check(::mprotect(data, kPage, kRW) == 0 && *data == 0x1234, "PROT_NONE lost backing on eject");
		Check(g.WinStats()->reasons[WM::kEjectBatch] == 1, "ejection count");
	}
	static void Lifetime(GemBacking& g, uint64_t base) {
		Check(g.EnableWindows(base, kSize), "open window");
		Check(g.MapView(base, kPage, 0, kRW) && g.MapView(base + kPage, kPage, 0, kRW), "aliases");
		*reinterpret_cast<uint32_t*>(base) = 0x1234;
		Check(g.WinCpuUnmap(base, kPage) == 1 && g.UnbindView(base, kPage), "partial CPU unmap");
		{
			std::lock_guard lock(g.m_lock);
			g.WinSettleBackingUnlocked(0, kPage);
		}
		Check(g.WinStats()->reasons[WM::kEjectBacking] == 1 && *reinterpret_cast<uint32_t*>(base + kPage) == 0x1234,
		      "surviving alias lost on backing change");
		Check(!g.Win()->At(0).cpu && !g.Win()->At(0).pieces.RefersTo(0, kPage), "stale handle after ejection");
	}
	static void Gpu(GemBacking& g, uint64_t base) {
		Check(g.EnableWindows(base, kSize) && !g.Win()->At(0).cpu, "GPU-only mode");
		g.m_va2 = true;
		Check(g.MapView(base, kPage, 0, kRW) && g.BindView(base, kPage, 0), "bind");
		Check(mock.order == "gw" && mock.waited == 1 && g.IsGpuRangeReady(base, kPage), "checked GPU publication");
		mock.order.clear();
		Check(g.BindView(base + kSize - kPage, 2 * kPage, kPage), "edge bind");
		Check(mock.order == "2w", "crossing bind must use VA2");
		mock.order.clear();
		g.m_va2 = false;
		mock.order.clear();
		{
			GemBacking::DeferVaSync scope(&g);
			Check(g.BindView(base, kPage, 0) && g.BindView(base + kPage, kPage, kPage), "coalesced binds");
			Check(mock.order == "gg" && !g.IsGpuRangeReady(base, kPage), "pending until outer wait");
		}
		Check(mock.order == "ggw" && g.IsGpuRangeReady(base, kPage), "one wait at scope end");
		mock.fail_wait = true;
		Check(!g.BindView(base, kPage, 0) && !g.IsGpuRangeReady(base, kPage), "timeout published a view");
		Check(g.UnbindView(base, kPage) && mock.gpu[0].gpu_flags == U::kGpuPrt, "unmap to PRT");
		g.m_va_explicit = g.m_va_flag10 = false;
		Check(g.UnbindView(base, kPage) && mock.gpu[0].gpu_flags == 0 && mock.gpu[0].op == U::kUnmap, "CLEAR translation");
	}
	static void Replay(GemBacking& g, uint64_t base) {
		Check(g.EnableWindows(base, kSize), "open");
		Check(g.SetMemoryType(0, kPage, 12), "coherent split");
		mock.gpu_error = ENOSPC;
		{
			GemBacking::WinScope batch(&g);
			Check(g.BindView(base, 2 * kPage, 0), "replay");
			Check(mock.order.empty() && !g.IsGpuRangeReady(base, kPage), "queued GPU publication");
		}
		Check(mock.gpu.size() == 2 && mock.gpu[0].gpu_flags != mock.gpu[1].gpu_flags, "lost coherent flags");
		Check(mock.order == "gvvw" && mock.waited == 3 && g.IsGpuRangeReady(base, 2 * kPage), "replay order/fence");
		Check(g.BindView(base, kPage, 0) && mock.order == "gvvwvw", "GPU fallback must stick");
	}
	static void Kfd(GemBacking& g, uint64_t base, int mode) {
		Check(g.AddDmemWindows(base, kSize, "test", {}) == 1 && !g.Win()->At(0).cpu, "DMEM only");
		KfdBusy::submitting++;
		Check(g.MapView(base, kPage, 0, kRW) && g.BindView(base, kPage, 0), "fresh");
		Check(mock.kfd == (mode == 2 ? 1u : 0u), "fresh flush policy");
		auto before = mock.kfd;
		Check(g.MapView(base, kPage, kPage, kRW) && g.BindView(base, kPage, kPage), "fixed replacement");
		Check(mock.kfd == before + 1 && g.VaChanges() != 0, "cached replacement missed");
		Check(g.UnbindView(base, kPage) && mock.kfd == before + 2, "unmap invalidation");
		Check(g.BindView(base, kPage, 0) && mock.kfd == before + 3, "cached PRT invalidation");
		KfdBusy::submitting--;
	}
};
} // namespace Libs::Graphics::NativeGpu

using Test = Libs::Graphics::NativeGpu::GemBackingMappingTest;

template<class Fn>
static void Run(const char* amm, const char* dmem, const char* flush, Fn test, bool fatal = false) {
	// Modes are read once. Isolate each configuration and expected abort.
	const auto child = ::fork();
	Check(child >= 0, "fork");
	if (child == 0) {
		::unsetenv("KYTY_AMM_WINMAP");
		::unsetenv("KYTY_DMEM_WINMAP");
		if (amm) ::setenv("KYTY_AMM_WINMAP", amm, 1);
		if (dmem) ::setenv("KYTY_DMEM_WINMAP", dmem, 1);
		::setenv("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP", flush, 1);
		void* p = ::mmap(nullptr, 2 * kSize, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
		Check(p != MAP_FAILED, "reservation");
		auto g = Test::Make();
		test(*g, reinterpret_cast<uint64_t>(p));
		g.reset();
		Check(mock.destroyed == mock.created && mock.closes == 1, "teardown");
		::munmap(p, 2 * kSize);
		::_exit(0);
	}
	int status = 0;
	Check(::waitpid(child, &status, 0) == child, "waitpid");
	Check(fatal ? WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT : WIFEXITED(status) && WEXITSTATUS(status) == 0, "child status");
}

int main() {
	const rlimit zero {};
	::setrlimit(RLIMIT_CORE, &zero);
	::unsetenv("KYTY_NATIVE_GPU_MTYPE");
	::unsetenv("KYTY_NATIVE_GPU_COHERENT_TYPES");
	::unsetenv("KYTY_NATIVE_GPU_KFD_MEMORY");
	::unsetenv("KYTY_NATIVE_GPU_RESIDENCY");
	::setenv("KYTY_NATIVE_GPU_ALWAYS_VALID", "1", 1);
	::setenv("KYTY_NATIVE_GPU_PRT_NET_SPLIT", "1", 1);
	::setenv("KYTY_AMM_VA_BATCH", "1", 1);
	::setenv("KYTY_NATIVE_GPU_VA_DEFER", "0", 1);
	::setenv("KYTY_AMM_WINMAP_BATCH", "1", 1);
	for (const char* bad: {"", "0", "1x", "20", "-1", "yes"}) Check(!WM::Mode(bad), "invalid mode");
	Run(nullptr, nullptr, "0", [](GemBacking& g, uint64_t base) {
		::setenv("KYTY_NATIVE_GPU_VA_DEFER", "1", 1);
		Check(g.EnableWindows(base, kSize), "MastaG default windows on supported kernel");
		Check(g.BindView(base, kPage, 0) && g.VaDeferredPoint() == mock.last_point &&
		      !g.IsGpuRangeReady(base, kPage), "deferred bind is pending");
		Check(g.WaitVaDeferred() && g.IsGpuRangeReady(base, kPage), "KFD wait confirms deferred fence");
	});
	Run("0", nullptr, "0", [](GemBacking& g, uint64_t base) {
		Check(!g.EnableWindows(base, kSize) && !g.AddDmemWindows(base, kSize, "disabled", {}) && !mock.query, "disabled mode probed");
	});
	Run("1", "1", "0", [](GemBacking& g, uint64_t base) {
		mock.enabled = false;
		Check(!g.EnableWindows(base, kSize) && !g.AddDmemWindows(base, kSize, "disabled", {}) && !mock.created, "disabled kernel");
		Check(!g.WinActive() && g.BindView(base, kPage, 0) && mock.order == "vw", "disabled kernel fallback");
	});
	Run("1", nullptr, "0", Test::Cpu);
	Run("1", nullptr, "0", Test::Lifetime);
	Run("2", nullptr, "0", [](GemBacking& g, uint64_t base) {
		Check(g.EnableWindows(base, kSize), "open");
		mock.gpu_error = EIO;
		g.BindView(base, kPage, 0);
	}, true);
	Run("2", nullptr, "0", [](GemBacking& g, uint64_t base) {
		::setenv("KYTY_NATIVE_GPU_PRESPLIT_EXACT", "1", 1);
		::setenv("KYTY_NATIVE_GPU_KERNEL_PRT_REMAINDER", "0", 1);
		Check(g.InstallPrtNet({{{0, 0}, {base, kSize}}}, 1) && g.EnableWindows(base, kSize), "net before windows");
		mock.order.clear();
		Check(g.BindView(base + kPage, kPage, 0) && mock.order == "ggw" && g.NetPresplits() == 1,
		      "exact PRT pre-split must precede the BO batch");
	});
	Run("2", nullptr, "0", Test::Gpu);
	Run("2", nullptr, "0", [](GemBacking& g, uint64_t base) {
		::setenv("KYTY_AMM_WINMAP_BATCH", "0", 1);
		Check(g.EnableWindows(base, kSize) && g.SetMemoryType(0, kPage, 12), "split setup");
		Check(g.BindView(base, 2 * kPage, 0) && mock.order == "ggw", "per-op submission keeps the checked bind fence");
	});
	Run("2", nullptr, "0", Test::Replay);
	Run("2", nullptr, "0", [](GemBacking& g, uint64_t base) {
		mock.fail_replay = true;
		Test::Replay(g, base);
	}, true);
	Run(nullptr, "2", "2", [](GemBacking& g, uint64_t base) { Test::Kfd(g, base, 2); });
	Run(nullptr, "2", "3", [](GemBacking& g, uint64_t base) { Test::Kfd(g, base, 3); });
	std::puts("NativeGpuWinMapTests: passed");
}
