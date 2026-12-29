// Direct presentation: the display reads the title's own buffers, so the GPU must not draw into one that is still on the screen. On the PS5 the GPU stops at
// WaitUntilSafeForRendering until the buffer's label is 0; here the native renderer holds the work behind it on the CPU for as long as video out says so
// (FlipQueue::DisplayKeeps, and DisplayMayKeep before that, from the translator).
//
// The real videoOut.cpp with its present thread, on a clock that only the waits move, between a title, a GPU and a display that are the test's own. The
// renderer's worker looks again only when it is told to (ShadowWakeHeld) or when the GPU has got on, so a missing call stands out: the title stops.
// What videoOut.cpp names and this never calls is not linked (nativeGpu.cmake).
#define KYTY_COMMON_PROFILER_H_
#define KYTY_PROFILER_BLOCK(...)
#define KYTY_PROFILER_FUNCTION(...)
#define KYTY_PROFILER_THREAD(...)
#include "graphics/presentation/videoOut.cpp"

#include <deque>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
constexpr int64_t kMs = 1000000, kStep = 50000;

struct World {
	const char*                 name    = "";
	int                         frames  = 240;
	int                         buffers = 2;
	int                         rate    = 1;    // the title's flip rate: 1 is 30 a second
	bool                        vrr     = true;
	bool                        gpu     = true; // its flips are released by the GPU, else the title asks for them once it has seen the frame done
	double                      before  = 0.8;  // so much of a frame's GPU work comes before the wait
	std::function<double(int)>  cost;           // a frame's GPU work, in ms
	bool                        hold    = true; // the renderer does as video out says
	bool                        asks    = true; // the title's GPU waits for its buffers (WaitUntilSafeForRendering)
	bool                        generation = false; // frame generation at 2x, whose generator takes `generator` ms for a picture
	double                      generator  = 4;
	std::map<int, std::function<void()>> at;    // after so many ms

	// What came of it.
	int     torn = 0, held = 0, shown = 0, vulkan = 0, asked_again = 0;
	int64_t longest_hold = 0, latest = 0; // `latest`: the longest that work stood still though the display had let its buffer go
	int64_t shortest = 1000 * kMs;        // that a picture was on the screen, however the next one came there
	double  took = 0; // s
	int     lent = 0, copied = 0, generated = 0, real = 0; // frame generation: the title's buffers and copies it got; its pictures on the screen and the title's
	int     spoilt = 0;                                    // the GPU drew into a buffer that was lent
	int     gave_up = 0;                                   // ... after a second at its wait
};
World*                          g = nullptr;
std::atomic<int64_t>            g_now {0};
std::atomic<bool>               g_waits {false}, g_go {false}, g_end {false};
bool                            g_woken = false, g_overlay = false;
Libs::VideoOut::VideoOutDriver* g_driver = nullptr;
alignas(64) std::byte           g_nothing[1 << 16]; // stands for the parts that are only passed on

#define CHECK(x)                                                                                                                                                  \
	do {                                                                                                                                                          \
		if (!(x)) {                                                                                                                                               \
			std::printf("VideoOutDirectTests.cpp:%d: %s: at %.2f ms: failed: %s\n", __LINE__, g != nullptr ? g->name : "", static_cast<double>(g_now) / 1e6 - 1000, #x); \
			std::fflush(stdout);                                                                                                                                  \
			std::_Exit(1);                                                                                                                                        \
		}                                                                                                                                                         \
	} while (false)
} // namespace

extern "C" int clock_gettime(clockid_t, timespec* ts) noexcept { // (steady_clock's too)
	const int64_t now = g_now.load();
	*ts               = {now / 1000000000, now % 1000000000};
	return 0;
}

using namespace Libs::VideoOut;
using namespace Libs;

// ---- The display ----
namespace Libs::Graphics {
struct Display {
	struct Sent {
		uint32_t pixmap;
		uint64_t token;
		int64_t  at, hold;
		bool     told = false;
		Presenter::Frame* frame = nullptr; // one of frame generation's, else video out's
	};
	DirectPresentCallbacks calls;
	std::deque<Sent>       queue;
	Sent                   on {};       // the picture on the screen
	bool                   shows = false, dead = false, off = false, gone = false;
	int64_t                since = 0;   // when it came there, or one of Kyty's presenter after it
	uint64_t               msc   = 0;
	// When each buffer (its pixmap) was last let go; now while it is on the screen.
	std::map<uint32_t, int64_t> free_since;

	// It keeps each picture for as long as the one after it says, takes 2 ms to get at one, and says so 1.5 ms before it is there (gamescopeDirect.cpp).
	void Work() {
		if (dead || queue.empty()) return;
		Sent&         next = queue.front();
		const int64_t turn = std::max(next.at + 2 * kMs, since != 0 ? since + std::max<int64_t>(next.hold, 1000000000 / 60) : 0);
		if (!next.told && g_now >= turn - 3 * kMs / 2) {
			next.told = true;
			++msc;
			if (next.frame == nullptr) calls.complete(next.token, msc, static_cast<uint64_t>(turn / 1000), DirectCompleteMode::Flip);
		}
		if (g_now < turn) return;
		const Sent former = std::exchange(on, next);
		const bool had    = std::exchange(shows, true);
		queue.pop_front();
		Appeared();
		g->shown += on.frame == nullptr ? 1 : 0;
		if (had) LetGo(former);
	}
	void Appeared() {
		if (since != 0) g->shortest = std::min(g->shortest, g_now - since);
		since = g_now;
	}
	void LetGo(const Sent& s);
	void Vulkan() { // a picture of Kyty's presenter takes the place of the title's buffer
		CHECK(queue.empty() || dead || gone);
		Appeared();
		if (std::exchange(shows, false) && !dead && !gone) LetGo(on);
	}
	void Lost() {
		gone = off = true;
		for (const Sent& s: std::exchange(queue, {})) {
			if (!s.told && s.frame == nullptr) calls.complete(s.token, 0, 0, DirectCompleteMode::Lost);
			LetGo(s);
		}
		calls.lost();
	}
	[[nodiscard]] bool Shows(uint32_t pixmap) const { return shows && on.pixmap == pixmap && !dead && !gone; }
};
Display* g_display = nullptr;

struct Presenter::Frame {
	uint32_t pixmap = 0; // the title's buffer, if it is lent
	uint64_t flip   = 0;
	bool     busy = true, made = false;
	int      shown = 0;
};
// The presenter with frame generation, as frameGenFixed.h and lentFrames.h have it: a flip hands over the generated picture, which the display shows once the
// GPU has made it, and the title's own follows half a frame later. A lent buffer goes back when the presenter and the display are done with it.
struct Generation {
	Presenter::Frame *            real = nullptr, *main = nullptr; // the one that waits for its time; the newest that was handed over
	int64_t                       due = 0, last = 0;
	std::map<uint32_t, uint64_t>  out; // the buffers that are lent, and for which flip
	std::function<void(uint64_t)> back;

	void Release(Presenter::Frame* f) {
		CHECK(std::exchange(f->busy, false));
		Unused(f);
	}
	void Unused(Presenter::Frame* f) {
		if (f->busy || f->shown != 0) return;
		if (f->pixmap != 0) {
			CHECK(out.erase(f->pixmap) == 1);
			g_display->free_since[f->pixmap] = g_now;
			if (back) back(f->flip);
		}
		delete f;
	}
	void PutUp(Presenter::Frame* f, int64_t ready) {
		if (Presenter::Frame* former = std::exchange(main, f); former != nullptr) Release(former);
		if (g_display->off) return; // (Kyty's swapchain has it)
		f->shown++;
		g_display->queue.push_back({.pixmap = f->pixmap != 0 ? f->pixmap : 1000, .token = 0, .at = ready, .hold = 0, .frame = f});
	}
	void Flip(Presenter::Frame* f) {
		(void)ShowReal();
		const int64_t interval = last != 0 ? g_now - last : 0;
		last                   = g_now;
		(f->pixmap != 0 ? g->lent : g->copied)++;
		if (interval < 30 * kMs || interval > 100 * kMs) return PutUp(f, g_now); // (no pair, or no refresh for a second picture)
		const int64_t ready = g_now + static_cast<int64_t>(g->generator * kMs);
		PutUp(new Presenter::Frame {.made = true}, ready);
		real = f;
		due  = ready + std::max<int64_t>(interval / 2, 17 * kMs);
	}
	bool ShowReal() {
		if (real == nullptr) return false;
		PutUp(std::exchange(real, nullptr), g_now);
		return true;
	}
	void Clear() {
		for (Presenter::Frame** f: {&real, &main}) {
			if (*f != nullptr) Release(std::exchange(*f, nullptr));
		}
	}
	// A display that owes an answer for two seconds is not asked again, and all it has comes back (frameDisplay.cpp).
	int64_t heard = 0;
	void    Watch() {
		auto&      display = *g_display;
		const auto ours    = [](const Display::Sent& s) { return s.frame != nullptr; };
		if (!display.dead || display.off || std::ranges::none_of(display.queue, ours)) heard = g_now;
		if (g_now - heard < 2000 * kMs) return;
		display.off = true;
		for (const Display::Sent& s: std::exchange(display.queue, {})) {
			CHECK(ours(s)); // (video out's own flips have a watch of their own)
			display.LetGo(s);
		}
		if (std::exchange(display.shows, false)) display.LetGo(display.on);
	}
};
Generation g_generation;
void Display::LetGo(const Sent& s) {
	if (s.frame == nullptr) {
		free_since[s.pixmap] = g_now;
		calls.idle(s.token);
		return;
	}
	(s.frame->made ? g->generated : g->real)++;
	s.frame->shown--;
	g_generation.Unused(s.frame);
}
struct DirectPresenter::Impl {
	Display display;
};
DirectPresenter::DirectPresenter(std::unique_ptr<Impl> impl): m_impl(std::move(impl)) {}
DirectPresenter::~DirectPresenter() = default;
std::unique_ptr<DirectPresenter> DirectPresenter::Create(SDL_Window*) {
	auto impl = std::make_unique<Impl>();
	g_display = &impl->display;
	return std::unique_ptr<DirectPresenter>(new DirectPresenter(std::move(impl)));
}
void     DirectPresenter::SetCallbacks(DirectPresentCallbacks calls) { m_impl->display.calls = std::move(calls); }
bool     DirectPresenter::Usable() const { return !m_impl->display.off; }
void     DirectPresenter::Disable(const char*) { m_impl->display.off = true; }
bool     DirectPresenter::WindowIs(uint32_t, uint32_t) const { return true; }
uint64_t DirectPresenter::LastMsc() const { return m_impl->display.msc; }
uint32_t DirectPresenter::InFlight() const { return static_cast<uint32_t>(m_impl->display.queue.size()); }
bool     DirectPresenter::HoldsFlips() const { return true; }
double   DirectPresenter::Patience() const { return 2.0; }
void     DirectPresenter::RemoveBuffer(uint32_t) {}
bool     DirectPresenter::Present(uint32_t pixmap, uint64_t token, uint64_t, bool, uint64_t hold_ns, bool) {
	if (m_impl->display.gone) return false;
	m_impl->display.queue.push_back({pixmap, token, g_now, static_cast<int64_t>(hold_ns)});
	return true;
}
std::unique_ptr<DirectPresenter> g_direct;
} // namespace Libs::Graphics

// ---- The title, the GPU and the renderer's worker ----
namespace {
using Graphics::g_display;

struct Frame {
	int      number = 0, buffer = 0;
	uint64_t request = 0;
	uint32_t ctx     = 0;
	double   cost    = 0;
	std::vector<uint32_t> flips; // released ahead of its wait
	bool     held = false;      // the translator cut there
	bool     free = false;      // what follows the wait is on the ring
	int64_t  held_since = 0;
	int64_t  stands     = 0;    // since when the GPU has been at the wait with nothing but the display to wait for
};
struct Machine {
	std::deque<Frame> ring; // submitted and not done; the GPU is at the first
	int      submitted = 0, done = 0;
	int      part = 0;      // of the first: 0 before the wait, 1 at it, 2 behind it
	int64_t  until = 0;     // when that part is over
	bool     drew_torn = false, spoilt = false;
	std::vector<uint32_t> contexts;
	std::vector<std::pair<int64_t, int>> by_call; // CPU flips: when the title has seen the frame, its buffer
	struct Copy {
		int64_t  done;
		uint64_t request;
		int      buffer;
	};
	std::deque<Copy> copies; // of flips that are not shown as they are

	static VideoOutConfig& Port() { return *g_driver->State().Get(1); }

	void Flip(uint64_t request, int buffer) {
		if (g_driver->State().GetFlipQueue().TryDirect(request, false)) return;
		if (g_driver->PrepareFlip(request, *reinterpret_cast<Graphics::CommandBuffer*>(g_nothing))) {
			copies.push_back({g_now + 7 * kMs / 10, request, buffer});
		} else {
			g_driver->CompleteFlip(request);
		}
	}
	void Copied() {
		if (copies.empty() || g_now < copies.front().done) return;
		const Copy copy = copies.front();
		copies.pop_front();
		g_display->free_since[static_cast<uint32_t>(copy.buffer) + 1] = g_now;
		g_driver->CompleteFlip(copy.request); // (which wakes who waits for the buffer)
	}
	void Submit() { // the title is two frames ahead of the GPU at most
		while (submitted < g->frames && static_cast<int>(ring.size()) < 2 && Port().flip_status.flipPendingNum < 4) {
			Frame f {.number = submitted, .buffer = submitted % g->buffers, .cost = g->cost(submitted), .flips = contexts};
			if (g->gpu) {
				CHECK(ReserveFlipRequest(g_driver->State(), 1, f.buffer, VIDEO_OUT_FLIP_MODE_VSYNC, submitted, FlipRequestSource::GpuEop, f.request) == 0);
				f.ctx = EopFlipContext(f.request);
				contexts.push_back(f.ctx);
				if (contexts.size() > 32) contexts.erase(contexts.begin());
			}
			// The translator, far ahead of the GPU. Yes and no have to agree with what the worker is told.
			const bool may = g->asks && g_driver->DisplayMayKeep(1, f.buffer, f.flips);
			CHECK(may || !g->asks || !g_driver->DisplayKeeps(1, f.buffer, f.flips, false));
			f.held       = g->hold && may;
			f.free       = !f.held;
			f.held_since = g_now;
			g->held += f.held ? 1 : 0;
			ring.push_back(std::move(f));
			submitted++;
			g_woken = true;
			if (ring.size() == 1) Start();
		}
	}
	void Start() { part = 0, until = g_now + static_cast<int64_t>(ring.front().cost * g->before * kMs); }
	// The worker: the first piece that is held; those behind it wait for it.
	void Look() {
		if (!std::exchange(g_woken, false)) return;
		for (Frame& f: ring) {
			if (f.free) continue;
			const bool passed = &f == &ring.front() && part != 0;
			g->asked_again++;
			if (g_driver->DisplayKeeps(1, f.buffer, f.flips, passed)) {
				if (!passed) return;
				f.stands = f.stands != 0 ? f.stands : g_now.load();
				if (g_now - f.stands < 1000 * kMs) return; // (nativeShadow.cpp, DisplayReady: then it draws)
				g->gave_up++;
			}
			f.free          = true;
			g->longest_hold = std::max(g->longest_hold, g_now - f.held_since);
		}
	}
	void Gpu() {
		if (ring.empty() || g_now < until) return;
		Frame&         f      = ring.front();
		const uint32_t pixmap = static_cast<uint32_t>(f.buffer) + 1;
		if (part == 0) {
			part    = 1;
			g_woken = true; // (the tracker has moved)
			Look();
		}
		if (part == 1) {
			if (!f.free) return;
			if (f.held && g_display->free_since.count(pixmap) != 0 && f.held_since < g_display->free_since[pixmap]) g->latest = std::max(g->latest, g_now - std::max(until, g_display->free_since[pixmap]));
			part  = 2;
			until = g_now + static_cast<int64_t>(f.cost * (1 - g->before) * kMs);
			drew_torn = spoilt = false;
		}
		if (part == 2 && g_now >= until) {
			const Frame over = f;
			ring.pop_front();
			done++;
			part = 0;
			if (!ring.empty()) Start();
			if (g->gpu) {
				uint64_t taken = 0;
				CHECK(g_driver->State().GetFlipQueue().TakeEopFlip(over.ctx, taken) && taken == over.request);
				Flip(taken, over.buffer);
			} else {
				by_call.emplace_back(g_now + kMs / 5, over.buffer);
			}
			g_woken = true;
			Submit();
		}
	}
	void Title() {
		if (!by_call.empty() && g_now >= by_call.front().first) {
			uint64_t request = 0;
			CHECK(ReserveFlipRequest(g_driver->State(), 1, by_call.front().second, VIDEO_OUT_FLIP_MODE_VSYNC, 0, FlipRequestSource::Cpu, request) == 0);
			const int buffer = by_call.front().second;
			by_call.erase(by_call.begin());
			Flip(request, buffer);
		}
		Submit();
	}
	void Work() {
		g_display->Work();
		Copied();
		Title();
		Look();
		Gpu();
		// The GPU draws into a buffer that is on the screen: a torn picture.
		if (part == 2 && !ring.empty() && !drew_torn && g_display->Shows(static_cast<uint32_t>(ring.front().buffer) + 1)) {
			drew_torn = true;
			g->torn++;
			if (std::getenv("TORN") != nullptr && g->hold) {
				const Frame& f = ring.front();
				std::printf("%s: at %.2f ms the GPU draws frame %d into buffer %d, which is on the screen; cut %d\n", g->name, static_cast<double>(g_now) / 1e6 - 1000, f.number, f.buffer, f.held ? 1 : 0);
			}
		}
		if (part == 2 && !ring.empty() && !spoilt && Graphics::g_generation.out.count(static_cast<uint32_t>(ring.front().buffer) + 1) != 0) {
			spoilt = true;
			g->spoilt++;
		}
		g_woken = g_woken || (g_now % kMs == 0 && !ring.empty() && ring.front().stands != 0);
		CHECK(ring.empty() || ring.front().free || g_now - ring.front().held_since < 2200 * kMs); // nobody is held for good
	}
};
Machine g_machine;
void Step() {
	g_now += kStep;
	if (g_now % kMs == 0) {
		if (const auto it = g->at.find(static_cast<int>(g_now / kMs) - 1000); it != g->at.end()) it->second();
	}
	g_machine.Work();
	const bool shown = (g_display->queue.empty() || g_display->dead || g_display->gone) && Graphics::g_generation.real == nullptr; // (a flip is over a little before its picture is there)
	if (g_machine.done >= g->frames && g_machine.by_call.empty() && g_machine.copies.empty() && Machine::Port().flip_status.flipPendingNum == 0 && shown) g_end = true;
}
void Pause() { // of the real time
	const timespec some {0, 200000};
	syscall(SYS_nanosleep, &some, nullptr);
}
void WaitForTheTitle() { // until the port is open
	g_waits = true;
	while (!g_go) Pause();
}
} // namespace

namespace Common {
void DbgExitIfHandler(const char* what, const char*, int line) { std::printf("EXIT_IF %s:%d\n", what, line), std::_Exit(1); }
void DbgNotImplementedHandler(const char* what, const char*, int line) { std::printf("not implemented %s:%d\n", what, line), std::_Exit(1); }
namespace Thread {
bool IsMainThread() { return true; }
int  GetThreadIdUnique() { return 1; }
void SleepNano(uint64_t nanos) { // the present thread's
	WaitForTheTitle();
	for (const int64_t until = g_now + static_cast<int64_t>(nanos); !g_end && g_now < until;) Step();
	if (g_end) Pause(); // (until the driver is taken down)
}
} // namespace Thread
// The present thread's with VRR, for the queue or the time. It returns whenever something may have been done, as a condition variable may.
bool CondVar::WaitFor(Mutex* mutex, uint32_t micros) {
	mutex->Unlock();
	WaitForTheTitle();
	if (!g_end) {
		Step();
	} else {
		Pause();
		g_now += static_cast<int64_t>(micros) * 1000;
	}
	mutex->Lock();
	return true;
}
} // namespace Common

namespace Libs::LibKernel {
uint64_t KYTY_SYSV_ABI KernelReadTsc() { return static_cast<uint64_t>(g_now.load()); }
uint64_t KYTY_SYSV_ABI KernelGetProcessTime() { return static_cast<uint64_t>(g_now / 1000); }
uint64_t KYTY_SYSV_ABI KernelGetProcessTimeCounter() { return static_cast<uint64_t>(g_now.load()); }
namespace EventQueue {
int KYTY_SYSV_ABI KernelTriggerEvent(KernelEqueue, uintptr_t, int16_t, void*) { return OK; }
int KYTY_SYSV_ABI KernelDeleteEvent(KernelEqueue, uintptr_t, int16_t) { return OK; }
} // namespace EventQueue
} // namespace Libs::LibKernel

// ---- The rest of the emulator ----
namespace Log {
bool IsSilent() { return true; }
} // namespace Log
namespace Config {
uint32_t     GetVblankFrequency() { return 60; }
bool         VblankFrequencyAuto() { return true; }
bool         GraphicsDebugDumpEnabled() { return false; }
bool         VrEnabled() { return false; }
LogDirection GetPrintfDirection() { return LogDirection::Silent; }
} // namespace Config
namespace Picture::Control {
FrameGen::PaceSettings ReadPaceSettings() { return {.mode = FrameGen::PaceMode::Off}; }
LedgerMode             ReadLedgerMode() { return LedgerMode::Off; }
} // namespace Picture::Control
namespace Picture::Run {
FrameGenMode FrameGen() { return g != nullptr && g->generation ? FrameGenMode::NativeMotion : FrameGenMode::Off; }
void         FgNoteFlip(int) {}
void         NoteTitleHdr(bool) {}
void         ModeSizesChanged() {}
uint64_t     FgFlipGuides(uint64_t, int) { return 0; }
void         FgAddDisplayBuffer(uint64_t, uint64_t) {}
} // namespace Picture::Run
namespace Loader {
bool SystemContentParamSfoGetInt(const char*, int32_t*) { return false; }
} // namespace Loader
namespace Loader::RenderModeTable {
bool AtOutputStatus(uint64_t) { return false; }
} // namespace Loader::RenderModeTable
namespace Loader::TimeStep {
bool Active() { return false; }
void Keep(double) {}
} // namespace Loader::TimeStep
namespace Libs::VideoOut {
namespace Vrr {
void     Start() {}
bool     Active() { return g != nullptr && g->vrr; }
bool     InUseOnDisplay() { return g != nullptr && g->vrr; }
bool     TellsTitle() { return true; }
bool     TitleSees() { return false; }
uint32_t DisplayHz() { return 60; }
bool     ByDisplay() { return true; }
double   PictureHz() { return 60; }
void     SetPegged(bool) {}
void     SetHeadset(bool) {}
} // namespace Vrr
namespace DisplayVblank {
Settings Chosen() { return {.follow = false}; }
bool     Read(Reading*) { return false; }
} // namespace DisplayVblank
} // namespace Libs::VideoOut
namespace Libs::Hmd2 {
bool InVrMode() { return false; }
} // namespace Libs::Hmd2
namespace Libs::Vr {
vk::Extent2D OpenXrEyeSize() { return {}; }
} // namespace Libs::Vr
namespace Libs::Graphics {
bool                     PerformanceOverlayEnabled() noexcept { return g_overlay; }
bool                     DirectPresentLive() { return true; }
void                     PerformanceOverlayRecordFlip(uint32_t, uint32_t) noexcept {}
SystemOverlayVisualState GetSystemOverlayVisualState() noexcept { return {}; }
void                     RenderDocOnGuestFlip(RenderContext&) {}
void TileGetTextureTotalSize(Prospero::BufferFormat, uint32_t width, uint32_t height, uint32_t, uint32_t, Prospero::TileMode, bool, TileSizeAlign& total) { total.size = width * height * 4; }
void ImageInfo::UpdateSize() {
	data.size               = 8u << 20u;
	tiling.block.block_size = 65536;
	pitch                   = extent.width;
}
void GuestGpu::Wake() {}
GuestGpu& RenderContext::GetGpu() const { return *reinterpret_cast<GuestGpu*>(g_nothing); }
namespace FrameGen {
bool Enabled() { return g != nullptr && g->generation; }
} // namespace FrameGen
namespace PostFx {
bool Active() { return false; }
} // namespace PostFx
namespace NativeGpu {
int  DisplayCopyMode() { return 0; }
bool DirectPresentWanted() { return true; }
void ShadowOnDirectFlip() {}
void ShadowWakeHeld() { g_woken = true; }
void ShadowFlipStats(double) {}
bool PrimaryRendering() { return false; }
bool ShadowDisplayPlain(uint64_t, uint32_t, uint64_t*) { return false; }
void ShadowYieldGfxRing() {}
bool ShadowShowsNativeFrames() { return false; }
bool ShadowDisplayWithoutDcc(uint64_t, uint64_t) { return false; }
void ShadowNoteFlipContext(uint32_t, uint64_t) {}
void ShadowReleaseDisplayBuffer(uint64_t, uint64_t) {}
void ShadowOnFlip(uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
} // namespace NativeGpu

struct Presenter::Impl {};
Presenter::Presenter(WindowContext&): m_impl(std::make_unique<Impl>()) {}
Presenter::~Presenter() = default;
Presenter::Frame& Presenter::PrepareFrame(CommandBuffer&, const ImageInfo&, uint64_t, HeadsetPicture) { return *new Frame; }
Presenter::Frame& Presenter::PrepareBlankFrame(uint32_t, uint32_t, bool, CommandBuffer*) { return *new Frame; }
void              Presenter::SetFrameGuides(Frame&, uint64_t) {}
void              Presenter::Discard(Frame& f) { g_generation.Release(&f); }
void              Presenter::Present(Frame& f) { g_generation.Release(&f); }
bool              Presenter::LendsBuffers() const noexcept { return g->generation; }
Presenter::Frame* Presenter::LendFrame(const ImageInfo&, uint64_t, uint32_t buffer, uint64_t flip) {
	return !g_display->off && g_generation.out.emplace(buffer, flip).second ? new Frame {.pixmap = buffer, .flip = flip} : nullptr;
}
void Presenter::SetLentBack(std::function<void(uint64_t)> back) { g_generation.back = std::move(back); }
void Presenter::ForgetLent(uint32_t) {}
void Presenter::Present(std::span<const Layer> layers) {
	CHECK(layers.size() == 1);
	if (g->generation || layers[0].frame->pixmap != 0) return g_generation.Flip(layers[0].frame);
	g->vulkan++;
	(void)g_generation.ShowReal();
	g_generation.Clear();
	g_display->Vulkan();
	g_generation.Release(layers[0].frame);
}
bool             Presenter::PresentLastFrame() { return true; }
bool             Presenter::IsHdrSupported() const noexcept { return false; }
bool             Presenter::HdrSwapchainEverUsed() const noexcept { return false; }
bool             Presenter::HoldsFrames() { return g->generation || g_generation.real != nullptr; }
bool             Presenter::DrawsOverDirect() const noexcept { return false; }
void             Presenter::OnDirectShown() noexcept {}
void             Presenter::MaintainDirect() { g_generation.Watch(); }
bool             Presenter::NeedsSystemOverlayRefresh() const noexcept { return false; }
RenderContext&   Presenter::Renderer() const noexcept { return *reinterpret_cast<RenderContext*>(g_nothing); }
bool             Presenter::PresentPendingFrame() { return g_generation.ShowReal(); }
bool             Presenter::FixedRefresh(const VideoOut::FixedVblank&) { return g_generation.ShowReal(); } // (the flip then waits for the next vblank)
double           Presenter::PendingSlotIn() { return std::numeric_limits<double>::infinity(); }
double           Presenter::PendingFrameIn(double) {
	return g_generation.real != nullptr ? static_cast<double>(std::max<int64_t>(g_generation.due - g_now, 0)) * 1e-9 : std::numeric_limits<double>::infinity();
}
bool             Presenter::FrameGenDynamic() { return false; }
bool             Presenter::FrameGenTick() { return false; }
void             Presenter::ClearLayer(int) { g_generation.Clear(); }
DirectPresenter* Presenter::Direct() const noexcept { return g_direct.get(); }
} // namespace Libs::Graphics

namespace {
World Play(World w) {
	g         = &w;
	g_machine = {};
	g_now     = 1000 * kMs;
	g_waits = g_go = g_end = false;
	g_woken = g_overlay = false;
	Graphics::g_generation = {};
	Graphics::g_direct     = Graphics::DirectPresenter::Create(nullptr);
	Graphics::Presenter presenter(*reinterpret_cast<Graphics::WindowContext*>(g_nothing));
	{
		// (the present thread's first vblank comes at once; it then waits until the port is open)
		g_video_out_driver = std::make_unique<VideoOutDriver>(1280, 720, presenter);
		g_driver           = g_video_out_driver.get();
		const timespec ms {0, 1000000};
		while (!g_waits) syscall(SYS_nanosleep, &ms, nullptr);
		CHECK(g_driver->State().Open(VIDEO_OUT_BUS_TYPE_MAIN, 0) == 1);
		auto& cfg      = Machine::Port();
		auto& group    = cfg.groups[0];
		group          = {};
		group.occupied = true;
		group.attribute.width        = 1280;
		group.attribute.height       = 720;
		group.attribute.pixel_format = 0x8000000000000000ULL;
		for (int i = 0; i < w.buffers; i++) {
			const auto     n       = static_cast<size_t>(i);
			const uint64_t address = 0x10000000ull + 0x1000000ull * n;
			cfg.buffers[n]         = {0, address, 0};
			cfg.direct[n]          = {.pixmap = static_cast<uint32_t>(i) + 1, .width = 1280, .height = 720, .address = address, .size = 8u << 20u};
		}
		CHECK(VideoOutSetFlipRate(1, w.rate) == 0);
		g_go = true;
		while (!g_end) syscall(SYS_nanosleep, &ms, nullptr);
		w.took = static_cast<double>(g_now - 1000 * kMs) * 1e-9;
		(void)g_driver->State().Close(1);
		g_video_out_driver.reset();
	}
	Graphics::g_direct.reset();
	if (std::getenv("TABLE") != nullptr) {
		std::printf("%-58s hold %d: %3d frames in %5.2f s, %3d shown directly, %3d by Vulkan; torn %3d, cut %3d, asked %4d times, held %5.1f ms at most, late %4.2f ms at most, a picture stays %5.2f ms at least\n",
		            w.name, w.hold ? 1 : 0, w.frames, w.took, w.shown, w.vulkan, w.torn, w.held, w.asked_again, static_cast<double>(w.longest_hold) / kMs,
		            static_cast<double>(w.latest) / kMs, static_cast<double>(w.shortest) / kMs);
		if (w.lent + w.copied != 0) std::printf("      lent %3d, copied %3d; on the screen %3d generated, %3d of the title's; drawn into while lent %d, after a second's wait %d\n", w.lent, w.copied, w.generated, w.real, w.spoilt, w.gave_up);
	}
	g = nullptr;
	return w;
}
std::function<double(int)> Even(double ms) {
	return [ms](int) { return ms; };
}
std::function<double(int)> Between(double low, double high, unsigned seed) {
	return [=](int i) { return low + (high - low) * static_cast<double>(std::mt19937(seed + static_cast<unsigned>(i))()) / 4294967295.0; };
}
// Nothing is drawn into a buffer that is on the screen, and nothing waits longer than it has to. The same without the hold, to see that it matters.
World Whole(World w, bool matters) {
	const World played = Play(w);
	CHECK(played.torn == 0 && played.shown + played.vulkan == played.frames && played.latest <= kStep);
	w.hold            = false;
	const World loose = Play(w);
	CHECK((loose.torn > 0) == matters);
	return played;
}
} // namespace

int main() {
	setvbuf(stdout, nullptr, _IOLBF, 0);
	for (const bool vrr: {true, false}) {
		// A light scene: each frame is done long before the one on the screen has had its time, and two buffers are all there is.
		Whole({.name = "two buffers, 30 a second, 18 ms", .vrr = vrr, .cost = Even(18)}, true);
		Whole({.name = "two buffers, 30 a second, the wait comes first", .vrr = vrr, .before = 0, .cost = Even(18)}, true);
		Whole({.name = "two buffers, 30 a second, the wait comes last", .vrr = vrr, .before = 0.98, .cost = Even(12)}, true);
		Whole({.name = "two buffers, 60 a second", .rate = 0, .vrr = vrr, .cost = Even(9)}, true);
		Whole({.name = "three buffers, 60 a second", .buffers = 3, .rate = 0, .vrr = vrr, .before = 0.1, .cost = Even(6)}, true);
		// A heavy one: the buffer is long off the screen. The work is not cut, where the translator can know.
		const World heavy = Whole({.name = "two buffers, 34 to 40 ms, the wait near the end", .vrr = vrr, .cost = Between(34, 40, 1)}, false);
		CHECK(heavy.longest_hold < 120 * kMs);
		// Anything, with flips by the GPU and by the title's call.
		for (unsigned seed = 0; seed < 24; seed++) {
			const World w {.name    = "anything",
			               .buffers = 2 + static_cast<int>(seed % 2),
			               .rate    = static_cast<int>(seed / 2 % 2),
			               .vrr     = vrr,
			               .gpu     = seed % 3 != 0,
			               .before  = 0.1 * (seed % 10),
			               .cost    = Between(4, seed % 4 == 0 ? 60 : 30, 100 + seed)};
			const World played = Play(w);
			CHECK(played.torn == 0 && played.shown + played.vulkan == played.frames && played.latest <= kStep);
		}
		// Flips change over to Kyty's presenter and back (an overlay without a plane of its own), again and again: the last buffer shown directly is the
		// display's until the first copy is there, and what waits for it goes on.
		for (const bool gpu: {true, false}) {
			World w {.name = "direct, copied, direct", .frames = 400, .vrr = vrr, .gpu = gpu, .cost = Between(10, 24, 7)};
			for (int at = 300; at < 12000; at += 337) w.at[at] = [] { g_overlay = !g_overlay; };
			const World played = Play(w);
			// (Four copies may be waiting for their turn when a direct flip comes, each for its 33 ms.)
			CHECK(played.torn == 0 && played.shown > 80 && played.vulkan > 80 && played.shown + played.vulkan == played.frames && played.longest_hold < 170 * kMs);
			CHECK(played.shortest > 33 * kMs);
		}
		// The display stops answering, or the connection to it is gone, while work waits for a buffer: the title goes on with copies.
		for (int at = 1000; at < 1040; at += 3) {
			World dead {.name = "the display is dead", .vrr = vrr, .cost = Even(15)}, lost = dead;
			lost.name   = "the connection is lost";
			dead.at[at] = [] { g_display->dead = true; };
			lost.at[at] = [] { g_display->Lost(); };
			const World d = Play(dead), l = Play(lost);
			CHECK(d.torn == 0 && d.vulkan > 150 && d.took < 11 && d.gave_up <= 2);
			CHECK(l.torn == 0 && l.vulkan > 150 && l.took < 9 && l.gave_up == 0);
		}
		// The display is set up anew, which takes a while: everything goes on afterwards as it was, with frame generation and without.
		for (const bool generation: {false, true}) {
			for (int at = 1000; at < 1040; at += 3) {
				World w {.name = generation ? "generated, the display is set up anew" : "the display is set up anew", .vrr = vrr, .cost = Even(15), .generation = generation};
				w.at[at]           = [] { g_display->dead = true; };
				w.at[at + 1500]    = [] { g_display->dead = false; };
				const World played = Play(w);
				CHECK(played.torn <= 1 && played.spoilt <= 2 && played.gave_up <= 2 && played.vulkan == 0 && played.took < 10.5);
				CHECK((generation ? played.lent : played.shown) > 230);
			}
		}
		// Frame generation reads the title's buffer and shows it, and the title gets it back later than without.
		const auto lent = [vrr](World w) {
			w.vrr = vrr, w.generation = true;
			const World played = Play(w);
			CHECK(played.torn == 0 && played.spoilt == 0 && played.lent + played.copied == played.frames && played.shown == 0 && played.vulkan == 0);
			CHECK(played.latest <= kStep);
			return played;
		};
		{
			// The wait late in the frame: all of them are lent, but the first ones, before the title has been seen to ask.
			const World late = lent({.name = "generated, 30 a second, the wait near the end", .cost = Even(24)});
			CHECK(late.copied < 12 && late.generated > late.frames - 12);
			lent({.name = "generated, 34 to 40 ms, the wait near the end", .cost = Between(34, 40, 1)});
			// It comes first, and the GPU needs all of the time: frame generation goes over to copies, and the title is as fast as with them.
			const World first = lent({.name = "generated, 34 to 40 ms, the wait comes first", .frames = 400, .before = 0, .cost = Between(34, 40, 1)});
			CHECK(first.lent < 80 && first.copied > 300);
			// It comes first in a light scene: nothing is lost by it.
			const World light = lent({.name = "generated, 30 a second, the wait comes first", .before = 0, .cost = Even(8)});
			CHECK(light.copied < 12);
		}
		// A title that does not ask gets copies, whatever it does.
		{
			const World silent = lent({.name = "generated, the title never asks", .cost = Even(20), .asks = false});
			CHECK(silent.lent == 0);
		}
		for (unsigned seed = 0; seed < 24; seed++) {
			lent({.name      = "generated, anything",
			      .buffers   = 2 + static_cast<int>(seed % 2),
			      .rate      = static_cast<int>(seed / 2 % 2),
			      .gpu       = seed % 3 != 0,
			      .before    = 0.1 * (seed % 10),
			      .cost      = Between(4, seed % 4 == 0 ? 60 : 30, 100 + seed),
			      .generator = 1.0 + seed % 7});
		}
		// Frame generation is turned on and off, and the display goes away, at any time.
		for (const bool gpu: {true, false}) {
			World w {.name = "generated, direct, generated", .frames = 400, .vrr = vrr, .gpu = gpu, .cost = Between(10, 24, 7)};
			for (int at = 300; at < 12000; at += 337) w.at[at] = [] { g->generation = !g->generation; };
			const World played = Play(w);
			CHECK(played.torn == 0 && played.spoilt == 0 && played.lent > 80 && played.shown > 80);
			CHECK(played.lent + played.copied + played.shown + played.vulkan == played.frames);
		}
		for (int at = 1000; at < 1040; at += 3) {
			World dead {.name = "generated, the display is dead", .vrr = vrr, .cost = Even(15), .generation = true}, lost = dead;
			lost.name   = "generated, the connection is lost";
			dead.at[at] = [] { g_display->dead = true; };
			lost.at[at] = [] { g_display->Lost(); };
			const World d = Play(dead), l = Play(lost);
			CHECK(d.torn == 0 && d.gave_up <= 2 && d.copied > 150 && d.took < 11);
			CHECK(l.torn == 0 && l.gave_up == 0 && l.copied > 150 && l.took < 9);
		}
	}
	std::puts("VideoOutDirectTests: ok");
	return 0;
}
