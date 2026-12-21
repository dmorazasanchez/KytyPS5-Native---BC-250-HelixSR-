// CPU-only integration regression: exercise the real GemBacking mapping methods
// with DRM ioctls replaced at link time. No render node, GPU submission or
// kernel settings are used.
#include "graphics/native_gpu/gemBacking.h"
#include "graphics/native_gpu/nativeKfd.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <cstdarg>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace std::chrono_literals;
using Libs::Graphics::NativeGpu::GemBacking;
using Libs::Graphics::NativeGpu::KfdEopEvent;
using Libs::Graphics::NativeGpu::KfdEopLog;

static std::promise<void> fence_entered, release_fence;
static auto fence_release = release_fence.get_future();
static std::atomic<bool> block_fence{false};
// A second blocked wait (txjc's #66 cases, in the KYTY_GEM_PENDING_INDEX child).
static std::promise<void> fence_entered2, release_fence2;
static auto fence_release2 = release_fence2.get_future();
static std::atomic<bool> block_fence2{false};
static std::atomic<unsigned> fence_calls{0};
static std::atomic<uint64_t> last_kfd_alloc_va{0};
static std::atomic<uint64_t> last_kfd_alloc_size{0};
static std::atomic<uint64_t> last_kfd_create_page_offset{0};
static std::atomic<unsigned> kfd_free_calls{0};
static std::atomic<unsigned> kfd_destroy_calls{0};
static std::atomic<bool> fail_kfd_create_event{false};

extern "C" int __wrap_ioctl(int, unsigned long request, ...) {
  va_list args;
  va_start(args, request);
  void *argument = va_arg(args, void *);
  va_end(args);
  if (request == DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT) {
    ++fence_calls;
    fence_point = *reinterpret_cast<const uint64_t *>(
        static_cast<drm_syncobj_timeline_wait *>(argument)->points);
    if (block_fence.exchange(false)) {
      fence_entered.set_value();
      fence_release.wait();
    } else if (block_fence2.exchange(false)) {
      fence_entered2.set_value();
      fence_release2.wait();
    }
  } else if (request == DRM_IOCTL_AMDGPU_GEM_USERPTR) {
    static uint32_t handle = 100;
    static_cast<drm_amdgpu_gem_userptr *>(argument)->handle = handle++;
  } else if (request == AMDKFD_IOC_ALLOC_MEMORY_OF_GPU) {
    auto *a = static_cast<kfd_ioctl_alloc_memory_of_gpu_args *>(argument);
    last_kfd_alloc_va = a->va_addr;
    last_kfd_alloc_size = a->size;
    a->handle = (static_cast<uint64_t>(a->gpu_id) << 32u) | 7ull;
    a->mmap_offset = 0;
  } else if (request == AMDKFD_IOC_FREE_MEMORY_OF_GPU) {
    ++kfd_free_calls;
  } else if (request == AMDKFD_IOC_CREATE_EVENT) {
    auto *a = static_cast<kfd_ioctl_create_event_args *>(argument);
    last_kfd_create_page_offset = a->event_page_offset;
    if (fail_kfd_create_event.load()) {
      errno = ENOMEM;
      return -1;
    }
    a->event_id = 3;
    a->event_slot_index = 3;
    a->event_page_offset = 0x8000000000000000ull;
  } else if (request == AMDKFD_IOC_DESTROY_EVENT) {
    ++kfd_destroy_calls;
  }
  return 0;
}

static void Check(bool ok, const char *message) {
  if (!ok) {
    std::fprintf(stderr, "NativeGpuMappingSyncTests: %s\n", message);
    std::abort();
  }
}

namespace Libs::Graphics::NativeGpu {
struct GemBackingMappingTest {
  static uint64_t VaPoint(const GemBacking &g) { return g.m_va_point; }
  // Holds the backing lock on another thread until the returned promise is set.
  static std::thread HoldLock(GemBacking &g, std::promise<void> &held,
                              std::shared_future<void> release) {
    return std::thread([&g, &held, release] {
      std::lock_guard<TimedMutex> lock(g.m_lock);
      held.set_value();
      release.wait();
    });
  }
  static size_t DmabufKnown(const GemBacking &g) {
    std::lock_guard<std::mutex> lock(g.m_dmabuf_known_mutex);
    return g.m_dmabuf_known.size();
  }
  static bool HasPending(const GemBacking &g) {
    std::lock_guard<TimedMutex> lock(g.m_lock);
    return g.m_has_pending || !g.m_pending_direct.empty() ||
           !g.m_pending_external.empty();
  }
  static bool PromoteBlock(GemBacking &g, uint64_t index,
                           bool exportable = false) {
    std::lock_guard<TimedMutex> lock(g.m_lock);
    return g.PromoteBlockUnlocked(index, exportable);
  }
  static bool DemoteBlock(GemBacking &g, uint64_t index) {
    std::lock_guard<TimedMutex> lock(g.m_lock);
    return g.DemoteBlockUnlocked(index);
  }
  // A mapping call whose VaSync settles when it leaves (a promotion, a carve, an
  // aperture change): one page-table update, no publication after it.
  static uint64_t CallSettlingAtEnd(GemBacking &g) {
    std::lock_guard<TimedMutex> lock(g.m_lock);
    GemBacking::VaSync va_sync(g);
    g.m_va_point = ++g.m_va_next_point; // as VaOp numbers its updates
    return g.m_va_point;
  }
  static std::unique_ptr<GemBacking> Make() {
    std::unique_ptr<GemBacking> g(new GemBacking);
    g->m_size = GemBacking::BlockSize();
    g->m_drm_fd = ::memfd_create("mock-drm-mapping-sync", MFD_CLOEXEC);
    Check(g->m_drm_fd >= 0 && ::ftruncate(g->m_drm_fd, g->m_size) == 0,
          "mock drm backing");
    g->m_mem_fd = ::memfd_create("mapping-sync-test", MFD_CLOEXEC);
    Check(g->m_mem_fd >= 0 && ::ftruncate(g->m_mem_fd, g->m_size) == 0,
          "memfd backing");
    void *alias = ::mmap(nullptr, g->m_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                         g->m_mem_fd, 0);
    Check(alias != MAP_FAILED, "alias backing");
    g->m_alias = static_cast<uint8_t *>(alias);
    g->m_blocks.resize(1);
    g->m_blocks[0].size = g->m_size;
    g->m_block_resident = std::make_unique<std::atomic<uint8_t>[]>(1);
    g->m_block_resident_count = 1;
    g->m_block_resident[0].store(0, std::memory_order_relaxed);
    g->m_va_syncobj = 1; // all DRM calls are intercepted by __wrap_ioctl
    return g;
  }
  static void SetNet(GemBacking &g, uint64_t start, uint64_t size) {
    g.m_net[0] = {start, size};
  }
};
} // namespace Libs::Graphics::NativeGpu

// KYTY_GEM_PENDING_INDEX=1 (txjc's #66, 63a114cdb, ported): run in a child
// process, since the switch is read once per process and the parent's cases
// check the default. Binds whose page-table update is waited for wait without
// the backing lock and publish their ranges only after it; an unbind meanwhile
// clips them; in a DeferVaSync scope they wait once at its end.
static void PendingIndexCases() {
  using Libs::Graphics::NativeGpu::GemBackingMappingTest;
  auto gem = GemBackingMappingTest::Make();
  void *reservation = ::mmap(nullptr, 0x8000, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  Check(reservation != MAP_FAILED, "pending: reserve host views");
  const auto base = reinterpret_cast<uint64_t>(reservation);

  // A concurrent unbind while BindView waits for its update: m_lock is free
  // during the wait, and the wait's end does not bring the unbound hole back.
  Check(gem->MapView(base, 0x4000, 0, PROT_READ | PROT_WRITE),
        "pending: MapView");
  block_fence2 = true;
  auto writer = std::async(std::launch::async,
                           [&] { return gem->BindView(base, 0x4000, 0); });
  Check(fence_entered2.get_future().wait_for(2s) == std::future_status::ready,
        "pending: the bind reached its wait");
  Check(!gem->IsGpuMapped(base),
        "pending: the bind is not published before its update landed");
  auto unbinder = std::async(std::launch::async, [&] {
    return gem->UnbindView(base + 0x1000, 0x2000);
  });
  Check(unbinder.wait_for(2s) == std::future_status::ready && unbinder.get(),
        "pending: an unbind does not wait behind the bind's wait");
  release_fence2.set_value();
  Check(writer.get(), "pending: the bind completes");
  Check(gem->IsGpuWritable(base) && !gem->IsGpuMapped(base + 0x1000) &&
            !gem->IsGpuMapped(base + 0x2000) &&
            gem->IsGpuWritable(base + 0x3000),
        "pending: the unbound hole stays unbound after the wait");
  Check(!GemBackingMappingTest::HasPending(*gem),
        "pending: nothing left pending after one wait");
  uint64_t lo = 0, hi = 0;
  Check(gem->GpuWritableRange(base + 0x3000, &lo, &hi) && lo == base + 0x3000 &&
            hi == base + 0x4000,
        "pending: the clipped tail is published as its own range");

  // In a DeferVaSync scope four BindViews wait once, at the scope's end; an
  // unbind and a CPU-only remap inside the scope clip the pending binds.
  Check(gem->UnbindView(base, 0x8000), "pending: reset before the scope");
  unsigned before = fence_calls;
  {
    GemBacking::DeferVaSync defer(gem.get());
    for (uint64_t off = 0; off < 0x8000; off += 0x2000) {
      Check(gem->MapView(base + off, 0x2000, off, PROT_READ | PROT_WRITE),
            "pending: MapView in the scope");
      Check(gem->BindView(base + off, 0x2000, off),
            "pending: BindView in the scope");
    }
    Check(fence_calls == before, "pending: no wait inside the scope");
    Check(!gem->IsGpuWritable(base) && !gem->IsGpuWritable(base + 0x6000),
          "pending: the scope's binds are not published before its end");
    Check(gem->UnbindView(base + 0x1000, 0x1000),
          "pending: unbind inside the scope");
    Check(gem->MapView(base + 0x2000, 0x2000, 0x2000, PROT_READ | PROT_WRITE),
          "pending: CPU-only remap inside the scope");
  }
  Check(fence_calls == before + 1,
        "pending: four binds in a scope make one wait");
  Check(gem->IsGpuWritable(base) && !gem->IsGpuMapped(base + 0x1000),
        "pending: surviving head published, unbound hole clipped");
  Check(gem->IsGpuMapped(base + 0x2000) && !gem->IsGpuWritable(base + 0x2000),
        "pending: the CPU-only remap is not overwritten by the older bind");
  Check(gem->IsGpuWritable(base + 0x4000) && gem->IsGpuWritable(base + 0x6000),
        "pending: the other binds are published at the scope's end");
  Check(!GemBackingMappingTest::HasPending(*gem),
        "pending: nothing left pending after the scope");

  // BindExternal (which never defers to the KFD submissions) the same way.
  before = fence_calls;
  {
    GemBacking::DeferVaSync defer(gem.get());
    Check(gem->BindExternal(base, 0x2000, true), "pending: BindExternal 1");
    Check(gem->BindExternal(base + 0x4000, 0x2000, false),
          "pending: BindExternal 2");
    Check(fence_calls == before, "pending: BindExternal does not wait in a scope");
  }
  Check(fence_calls == before + 1, "pending: two BindExternals make one wait");
  Check(gem->UnbindView(base, 0x8000), "pending: drop the direct views");
  Check(gem->IsGpuWritable(base) && gem->IsGpuMapped(base + 0x4000) &&
            !gem->IsGpuWritable(base + 0x4000),
        "pending: BindExternals published with their protection");
  // Outside a scope a BindExternal waits on its own, after the lock.
  before = fence_calls;
  Check(gem->BindExternal(base + 0x2000, 0x1000, true) &&
            fence_calls == before + 1 && gem->IsGpuWritable(base + 0x2000) &&
            !GemBackingMappingTest::HasPending(*gem),
        "pending: a BindExternal outside a scope waits once and publishes");
  gem.reset();
  ::munmap(reservation, 0x8000);
}

// (superkeka's 6068915c8, AMM waits at events) With KYTY_NATIVE_GPU_VA_DEFER
// (its default) a bind returns without waiting; VaIssuedPoint() gives the
// point its update reaches, and WaitVaLanded() waits for it once, without the
// backing lock: a landed point needs no ioctl. In a child: the parent turns
// VA_DEFER off, and the switch is read once per process.
static void WaitAtEventsCases() {
  using Libs::Graphics::NativeGpu::GemBackingMappingTest;
  auto g = GemBackingMappingTest::Make();
  void *reservation = ::mmap(nullptr, 0x8000, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  Check(reservation != MAP_FAILED, "events: reserve host views");
  const auto base = reinterpret_cast<uint64_t>(reservation);
  Check(g->VaIssuedPoint() == 0 && g->VaLanded(0), "events: nothing issued yet");
  fence_calls = 0;
  Check(g->MapView(base, 0x2000, 0, PROT_READ | PROT_WRITE) &&
            g->BindView(base, 0x2000, 0) &&
            g->MapView(base + 0x2000, 0x2000, 0x2000, PROT_READ | PROT_WRITE) &&
            g->BindView(base + 0x2000, 0x2000, 0x2000),
        "events: two binds");
  const uint64_t point = g->VaIssuedPoint();
  Check(point != 0 && point == GemBackingMappingTest::VaPoint(*g) &&
            fence_calls == 0 && !g->VaLanded(point),
        "events: the binds left their updates (VA_DEFER), not landed yet");
  Check(g->IsGpuWritable(base) && g->IsGpuWritable(base + 0x2000),
        "events: published as bound");
  Check(g->WaitVaLanded(point - 1) && fence_calls == 1 && g->VaLanded(point - 1) &&
            !g->VaLanded(point),
        "events: a wait for an earlier point");
  Check(g->WaitVaLanded(point) && fence_calls == 2 && g->VaLanded(point),
        "events: one wait lands them");
  Check(g->WaitVaLanded(point) && g->WaitVaLanded(point - 1) && fence_calls == 2,
        "events: a landed point needs no ioctl");
  g.reset();
  ::munmap(reservation, 0x8000);
}

// KYTY_GEM_DMABUF_CACHE=1 (superkeka's 6068915c8): a display buffer's dma-buf
// pieces asked again come without the backing lock, until a buffer is closed;
// at most 16 answers are kept.
static void DmabufCacheCases() {
  using Libs::Graphics::NativeGpu::GemBackingMappingTest;
  auto g = GemBackingMappingTest::Make();
  void *reservation = ::mmap(nullptr, 0x8000, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  Check(reservation != MAP_FAILED, "dmabuf: reserve host views");
  const auto base = reinterpret_cast<uint64_t>(reservation);
  Check(g->MapView(base, 0x8000, 0, PROT_READ | PROT_WRITE), "dmabuf: MapView");
  Check(GemBackingMappingTest::PromoteBlock(*g, 0, true),
        "dmabuf: block on an exportable buffer");
  std::vector<GemBacking::DmabufPiece> first, again;
  Check(g->DmabufPieces(base + 0x1000, 0x2000, first) && first.size() == 1 &&
            first[0].fd >= 0 && first[0].bo_offset == 0x1000 && first[0].len == 0x2000,
        "dmabuf: pieces of a resident range");
  auto ask_while_locked = [&](uint64_t at, uint64_t size,
                              std::vector<GemBacking::DmabufPiece> &out) {
    std::promise<void> held, release;
    std::shared_future<void> released = release.get_future().share();
    std::thread holder = GemBackingMappingTest::HoldLock(*g, held, released);
    held.get_future().wait();
    auto asked = std::async(std::launch::async,
                            [&] { return g->DmabufPieces(at, size, out); });
    const bool without_lock = asked.wait_for(500ms) == std::future_status::ready;
    release.set_value();
    holder.join();
    Check(asked.get(), "dmabuf: the pieces are found");
    return without_lock;
  };
  Check(ask_while_locked(base + 0x1000, 0x2000, again) && again.size() == 1 &&
            again[0].fd == first[0].fd && again[0].bo_offset == first[0].bo_offset &&
            again[0].len == first[0].len,
        "dmabuf: asked again, the same pieces come without the backing lock");
  // Every answer is kept by backing range; no more than 16 of them.
  for (uint64_t at = 0; at < 0x8000; at += 0x1000) {
    for (uint64_t len = 0x1000; at + len <= 0x8000; len += 0x1000) {
      std::vector<GemBacking::DmabufPiece> p;
      Check(g->DmabufPieces(base + at, len, p), "dmabuf: many ranges");
    }
  }
  Check(GemBackingMappingTest::DmabufKnown(*g) == 16, "dmabuf: 16 answers kept");
  // A buffer closed (here: the block demoted) ends every kept answer.
  Check(GemBackingMappingTest::DemoteBlock(*g, 0), "dmabuf: block demoted");
  std::vector<GemBacking::DmabufPiece> after;
  Check(!g->DmabufPieces(base + 0x1000, 0x2000, after),
        "dmabuf: no pieces once the block is not resident");
  Check(GemBackingMappingTest::PromoteBlock(*g, 0, true), "dmabuf: promoted again");
  Check(!ask_while_locked(base + 0x1000, 0x2000, after) && after.size() == 1,
        "dmabuf: after a buffer closed the answer is looked up under the lock again");
  g.reset();
  ::munmap(reservation, 0x8000);
}

// KYTY_GEM_MAPBO_PREFIX=1 (superkeka's 6068915c8): views of an always-valid
// block's buffer map only up to the piece's end; they still reach the right
// bytes of the buffer, at its start and inside it.
static void MapBoPrefixCases() {
  using Libs::Graphics::NativeGpu::GemBackingMappingTest;
  auto g = GemBackingMappingTest::Make();
  void *reservation = ::mmap(nullptr, 0x8000, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  Check(reservation != MAP_FAILED, "mapbo: reserve host views");
  const auto base = reinterpret_cast<uint64_t>(reservation);
  Check(g->MapView(base, 0x2000, 0x3000, PROT_READ | PROT_WRITE) &&
            g->MapView(base + 0x2000, 0x2000, 0, PROT_READ | PROT_WRITE),
        "mapbo: two views, one inside the block and one at its start");
  Check(GemBacking::AlwaysValidWanted() && GemBackingMappingTest::PromoteBlock(*g, 0, false),
        "mapbo: block on its always-valid buffer");
  const uint64_t a = 0x5052454649584131ull, b = 0x5052454649584232ull;
  std::memcpy(reinterpret_cast<void *>(base + 0x1ff8), &a, sizeof(a));
  std::memcpy(reinterpret_cast<void *>(base + 0x2000), &b, sizeof(b));
  uint64_t ra = 0, rb = 0;
  Check(::pread(g->DrmFd(), &ra, sizeof(ra), 0x3000 + 0x1ff8) == sizeof(ra) && ra == a,
        "mapbo: a view inside the buffer writes its bytes");
  Check(::pread(g->DrmFd(), &rb, sizeof(rb), 0) == sizeof(rb) && rb == b,
        "mapbo: a view at the buffer's start writes its bytes");
  g.reset();
  ::munmap(reservation, 0x8000);
}

static void RunInChild(void (*cases)(), const char *const *env, const char *name) {
  std::fflush(stdout);
  std::fflush(stderr);
  if (const pid_t child = ::fork(); child == 0) {
    for (const char *const *e = env; *e != nullptr; e += 2) {
      ::setenv(e[0], e[1], 1);
    }
    cases();
    std::printf("NativeGpuMappingSyncTests: %s cases passed\n", name);
    std::fflush(stdout);
    ::_exit(0);
  } else {
    int status = 0;
    const bool ok = child > 0 && ::waitpid(child, &status, 0) == child &&
                    WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!ok) {
      std::fprintf(stderr, "NativeGpuMappingSyncTests: %s cases (child process) failed\n", name);
      std::abort();
    }
  }
}

int main() {
  // Cases that need other switches first, each in a child (no threads exist yet).
  {
    static const char *const env[] = {nullptr};
    RunInChild(WaitAtEventsCases, env, "AMM waits at events (VA_DEFER on)");
  }
  {
    static const char *const env[] = {"KYTY_GEM_DMABUF_CACHE", "1", nullptr};
    RunInChild(DmabufCacheCases, env, "KYTY_GEM_DMABUF_CACHE=1");
  }
  {
    static const char *const env[] = {"KYTY_GEM_MAPBO_PREFIX", "1", nullptr};
    RunInChild(MapBoPrefixCases, env, "KYTY_GEM_MAPBO_PREFIX=1");
  }
  {
    static const char *const env[] = {"KYTY_NATIVE_GPU_VA_DEFER", "0", "KYTY_AMM_VA_BATCH", "1",
                                      "KYTY_GEM_PENDING_INDEX", "1", nullptr};
    RunInChild(PendingIndexCases, env, "KYTY_GEM_PENDING_INDEX=1");
  }
  // The fence waits these cases count are the mapping calls' own (deferred to the KFD submissions by default).
  ::setenv("KYTY_NATIVE_GPU_VA_DEFER", "0", 1);
  // The DeferVaSync case below needs the batching on; it is off by default on this line (KYTY_AMM_VA_BATCH=1 opts in).
  ::setenv("KYTY_AMM_VA_BATCH", "1", 1);
  auto gem = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make();
  void *reservation = ::mmap(nullptr, 0x8000, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  Check(reservation != MAP_FAILED, "reserve host views");
  const auto base = reinterpret_cast<uint64_t>(reservation);
  Check(gem->MapView(base, 0x2000, 0, PROT_READ | PROT_WRITE), "MapView");
  Check(gem->IsBacked(base) && gem->IsGpuMapped(base) &&
            !gem->IsGpuWritable(base),
        "CPU view publication");
  Check(gem->BindView(base, 0x2000, 0), "first BindView");
  Check(gem->IsGpuWritable(base) && fence_calls == 1,
        "binding retains its fence wait");
  Check(gem->MapView(base + 0x4000, 0x2000, 0x4000, PROT_READ | PROT_WRITE),
        "second MapView");
  block_fence = true;
  auto writer = std::async(std::launch::async, [&] {
    return gem->BindView(base + 0x4000, 0x2000, 0x4000);
  });
  Check(fence_entered.get_future().wait_for(2s) == std::future_status::ready,
        "writer reached fence");
  auto reader = std::async(std::launch::async, [&] {
    uint64_t lo = 0, hi = 0;
    Check(gem->IsGpuMapped(base) && gem->IsBacked(base),
          "mapping queries while backing lock is held");
    Check(gem->GpuWritableRange(base + 4, &lo, &hi) && lo == base &&
              hi == base + 0x2000,
          "writable range while backing lock is held");
    Check(!gem->IsGpuMapped(base + 0x4000), "pending bind not published early");
  });
  Check(reader.wait_for(2s) == std::future_status::ready,
        "queries must finish before GPU fence is released");
  reader.get();
  release_fence.set_value();
  Check(writer.get() && fence_calls == 2,
        "one fence wait per bind, including explicit Finish");
  Check(gem->IsGpuWritable(base + 0x4000), "binding published after wait");
  const auto generation = gem->ViewsGeneration();
  Check(gem->UnbindView(base + 0x1000, 0x4000), "partial unbind");
  Check(gem->ViewsGeneration() > generation, "unbind invalidates query cache");
  Check(gem->IsGpuWritable(base) && !gem->IsGpuMapped(base + 0x1000) &&
            !gem->IsGpuMapped(base + 0x4000) &&
            gem->IsGpuWritable(base + 0x5000),
        "unbound hole and surviving tails");

  // External registration and a partial removal recreate both surviving
  // buffers. The index must publish those tails and their protection, with no
  // stale coverage of the removed hole.
  Check(gem->BindExternal(base + 0x2000, 0x3000, true), "external bind");
  Check(gem->IsGpuWritable(base + 0x3000) && !gem->IsBacked(base + 0x3000),
        "external query");
  Check(gem->UnbindExternal(base + 0x3000, 0x1000), "external partial unbind");
  Check(gem->IsGpuWritable(base + 0x2000) && !gem->IsGpuMapped(base + 0x3000) &&
            gem->IsGpuWritable(base + 0x4000),
        "external surviving tails");
  Check(gem->BindExternal(base + 0x2000, 0x1000, false),
        "external protection replacement");
  Check(gem->IsGpuMapped(base + 0x2000) && !gem->IsGpuWritable(base + 0x2000),
        "external read-only protection");
  // KfdEopEvent Linux 7.3+ user-allocated 32 KiB signal page ABI (mock KFD + memfd).
  {
    const int fake_drm = ::memfd_create("kfd-signal-test", MFD_CLOEXEC);
    Check(fake_drm >= 0 && ::ftruncate(fake_drm, 4096 * 8) == 0, "fake drm memfd");
    constexpr uint32_t kGpuId = 12792;
    constexpr uint64_t kVa = 0x6e0200000000ull;
    kfd_free_calls = 0;
    kfd_destroy_calls = 0;
    fail_kfd_create_event = false;
    {
      KfdEopEvent ev;
      const uint32_t id = ev.Stock(99, kGpuId, fake_drm, kVa);
      Check(id == 3, "KfdEopEvent::Stock returns created event id");
      Check(last_kfd_alloc_va.load() == kVa && last_kfd_alloc_size.load() == 4096 * 8,
            "KfdEopEvent allocates 32 KiB at signal_va");
      Check(last_kfd_create_page_offset.load() == ((static_cast<uint64_t>(kGpuId) << 32u) | 7ull),
            "KfdEopEvent passes BO handle in event_page_offset");
      Check(ev.SignalPage() != nullptr && ev.SignalPage()[3] == 1,
            "KfdEopEvent mmaps signal page via drm_fd and arms slot");
      KfdEopLog log;
      Check(log.Open(99, ev.SignalPage()), "KfdEopLog reuses shared signal page");
    }
    Check(kfd_destroy_calls.load() == 1, "KfdEopEvent destroys event on teardown");
    Check(kfd_free_calls.load() == 0, "KfdEopEvent does not free bound signal page BO");

    // Failed CREATE_EVENT must free the unused KFD signal BO.
    kfd_free_calls = 0;
    fail_kfd_create_event = true;
    {
      KfdEopEvent ev;
      Check(ev.Stock(99, kGpuId, fake_drm, kVa) == 0, "failed CREATE_EVENT returns 0");
    }
    Check(kfd_free_calls.load() == 1, "unused signal BO freed on CREATE_EVENT failure");
    fail_kfd_create_event = false;
    ::close(fake_drm);
  }

  gem.reset();

  // In a DeferVaSync scope the binds do not wait, under the lock or after it;
  // who takes the point waits once, and only then are the old translations
  // marked stale, before anybody sees the point as landed.
  {
    auto g = Libs::Graphics::NativeGpu::GemBackingMappingTest::Make();
    Libs::Graphics::NativeGpu::GemBackingMappingTest::SetNet(
        *g, base, 0x8000);
    auto map = [&](uint64_t at) {
      return g->MapView(base + at, 0x2000, at, PROT_READ | PROT_WRITE) &&
             g->BindView(base + at, 0x2000, at);
    };
    fence_calls = 0;
    const auto changes = g->VaChanges();
    uint64_t point = 0;
    {
      GemBacking::DeferVaSync defer(g.get());
      Check(map(0) && map(0x4000), "binds in a deferred scope");
      {
        GemBacking::DeferVaSync nested(g.get());
        Check(map(0x2000) && nested.Take() == 0, "a nested scope keeps it");
      }
      point = defer.Take();
    }
    Check(point != 0 && fence_calls == 0, "no fence wait in the scope");
    Check(g->IsGpuWritable(base + 0x4000), "published as bound");
    Check(g->VaChanges() == changes && !g->VaLanded(point),
          "not stale and not landed before the wait");
    Check(g->WaitVaUpdates(50, point - 1) && fence_calls == 1 &&
              !g->VaLanded(point),
          "a wait for an earlier point");
    const auto early = g->VaChanges();
    Check(g->WaitVaUpdates(50, point) && fence_calls == 2 &&
              g->VaLanded(point) && g->VaChanges() > early,
          "one wait lands them all and marks the translations stale");
    Check(g->WaitVaUpdates(50, point) && fence_calls == 2,
          "a landed point needs no ioctl");
    {
      GemBacking::DeferVaSync defer(g.get());
      Check(g->UnbindView(base, 0x2000) && map(0), "bind again");
    }
    Check(fence_calls == 3, "a scope left without Take waits once");
    const auto before = g->VaChanges();
    Check(g->UnbindView(base, 0x2000) && map(0) && fence_calls == 4 &&
              g->VaChanges() > before,
          "outside a scope each bind waits");
  }
  ::munmap(reservation, 0x8000);
  std::puts("NativeGpuMappingSyncTests: passed (mock DRM/KFD; no GPU used)");
}
