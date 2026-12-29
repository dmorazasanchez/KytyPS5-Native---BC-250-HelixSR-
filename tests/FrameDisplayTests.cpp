// Who has a frame, and when it comes back: the presenter's pool, the title's display buffers that are lent to it, and the display (presenterFrames.cpp,
// lentFrames.cpp and frameDisplay.cpp as they are), against a presenter, a GPU and a display of the test's own that do things in any order.
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/presentation/window/frameDisplay.h"
#include "graphics/presentation/window/frameGenSetting.h"
#include "graphics/presentation/window/lentFrames.h"
#include "graphics/presentation/window/presenterFrames.h"
#include "graphics/presentation/window/windowInternal.h"

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <unistd.h>
#include <vector>

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE
using namespace Libs::Graphics;
using Frame = Presenter::Frame;

namespace {
int g_seed = -1;
#define CHECK(CONDITION) ((CONDITION) ? void() : (std::printf("%s:%d: seed %d: failed: %s\n", __FILE_NAME__, __LINE__, g_seed, #CONDITION), std::exit(1)))

constexpr vk::Extent2D kSize {3840, 2160};
constexpr vk::Format   kFormat = vk::Format::eR8G8B8A8Unorm;

struct Flip {
	uint32_t                   buffer;
	uint64_t                   token;
	GamescopeDirect::Listener* listener;
	bool                       completed = false;
};
struct World {
	std::mt19937         random {1};
	uint64_t             gpu = 0; // the last tick that it has done
	std::set<vk::Image>  images;  // that exist
	uint64_t             next_image = 1;
	bool                 memory     = true; // for more pictures that the display reads
	uint64_t             vram       = 0;    // 0: default test budget (256 MiB); >0: simulated hardware VRAM
	bool                 whole      = true; // a display buffer of the title's is one buffer object
	std::set<uint32_t>   buffers;           // the display's own of the pool's frames
	uint32_t             next_buffer = 100;
	std::deque<Flip>     flips; // that the display has, the first one on the screen
	bool                 usable = true, takes = true;
	std::map<uint64_t, uint32_t> loans; // that are out, and their buffers
	uint64_t                     next_flip = 1;
	std::function<void()>        left; // happens on another thread just after the listener is gone

	bool Percent(int percent) { return static_cast<int>(random() % 100) < percent; }
	bool AtDisplay(uint32_t buffer) const { // (one that is given up has nothing)
		return usable && std::ranges::any_of(flips, [buffer](const Flip& f) { return f.buffer == buffer && f.listener != nullptr; });
	}
};
World* g = nullptr;

template <class T> struct Raw { // what the files only pass around, or read a member of
	alignas(T) std::byte bytes[sizeof(T)] {};
	T& operator*() { return *reinterpret_cast<T*>(bytes); }
};
} // namespace

// ---- the emulator around them ----
namespace Common {
void DbgExitIfHandler(const char* what, const char*, int line) { std::printf("EXIT_IF %s:%d\n", what, line), std::_Exit(1); }
void DbgExitHandler(const char* file, int line) { std::printf("EXIT %s:%d\n", file, line), std::_Exit(1); }
} // namespace Common
namespace Libs::Graphics {
void RequireVulkanSuccess(vk::Result, const char*) {}
void GraphicContext::DeleteImage(VulkanImage& image) {
	CHECK(g->images.erase(image.image) == 1);
	image.image = nullptr;
}
bool GraphicContext::CreateImage(const vk::ImageCreateInfo& info, VulkanImage& image) {
	image.image  = reinterpret_cast<VkImage>(g->next_image++);
	image.extent = info.extent;
	image.format = info.format;
	image.usage  = info.usage;
	g->images.insert(image.image);
	return true;
}
bool FrameGen::Enabled() { return true; }
int  MasterSemaphore::Share() const { return ::open("/dev/null", O_RDONLY | O_CLOEXEC); }
bool CommandScheduler::IsFree(uint64_t tick) { return g->gpu >= tick; }
void CommandScheduler::Wait(uint64_t tick) { g->gpu = std::max(g->gpu, tick); }
namespace NativeGpu {
void ShadowYieldGfxRing() {}
bool ShadowDmabufPieces(uint64_t, uint64_t size, std::vector<NativeDmabufPiece>& out) {
	out.assign(g->whole ? 1 : 2, NativeDmabufPiece {.fd = 0, .bo_size = size, .bo_offset = 0, .len = size});
	return true;
}
} // namespace NativeGpu
bool CanMakeScanOutImages(const GraphicContext&) { return true; }
uint64_t ScanOutVramSize(const GraphicContext&) { return g != nullptr ? g->vram : 0; }
static bool NewScanOut(ScanOutImage* out, uint64_t bytes = 0) {
	out->image = reinterpret_cast<VkImage>(g->next_image++);
	out->bytes = bytes;
	g->images.insert(out->image);
	return true;
}
bool MakeScanOutImage(GraphicContext&, vk::Extent2D extent, vk::Format, vk::ImageUsageFlags, ScanOutImage* out) {
	return g->memory && NewScanOut(out, EstimateScanOutBytes(extent));
}
bool ImportScanOutImage(GraphicContext&, int, uint64_t, uint64_t size, vk::Extent2D, vk::Format, vk::ImageUsageFlags, ScanOutImage* out, ScanOutError*) {
	return NewScanOut(out, size);
}
void FreeScanOutImage(GraphicContext&, ScanOutImage* image) {
	if (image->image != nullptr) CHECK(g->images.erase(image->image) == 1);
	*image = {};
}
DirectSurface SurfaceOf(GraphicContext&, const ScanOutImage&, vk::Extent2D extent) {
	return {.dmabuf_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC), .offset = 0, .width = extent.width, .height = extent.height, .stride = extent.width * 4, .depth = 0};
}

// ---- the display ----
struct GamescopeDirect::Impl {};
GamescopeDirect::GamescopeDirect(std::unique_ptr<Impl> impl): m_impl(std::move(impl)) {}
GamescopeDirect::~GamescopeDirect() = default;
std::unique_ptr<GamescopeDirect> GamescopeDirect::Create(uint32_t) { return std::unique_ptr<GamescopeDirect>(new GamescopeDirect(std::make_unique<Impl>())); }
bool     GamescopeDirect::Usable() const { return g->usable; }
void     GamescopeDirect::Disable(const char*) { g->usable = false; }
uint8_t  GamescopeDirect::FormatFor(uint64_t) const { return 1; }
bool     GamescopeDirect::WindowIs(uint32_t width, uint32_t height) const { return width == kSize.width && height == kSize.height; }
uint32_t GamescopeDirect::AddBuffer(const DirectSurface&) { return *g->buffers.insert(g->next_buffer++).first; }
void     GamescopeDirect::RemoveBuffer(uint32_t buffer) { CHECK(g->buffers.erase(buffer) == 1); }
uint32_t GamescopeDirect::AddTimeline(int syncobj) { return syncobj >= 0 ? 1 : 0; }
bool     GamescopeDirect::Present(const Picture& picture) {
	CHECK(picture.buffer < 100 || g->buffers.count(picture.buffer) == 1);
	CHECK((picture.timeline != 0) == (picture.point > g->gpu)); // (it waits for the GPU if it has to, and only then)
	if (g->takes) g->flips.push_back({picture.buffer, picture.token, picture.listener});
	return g->takes;
}
void GamescopeDirect::Leave(Listener& listener) {
	for (Flip& f: g->flips) f.listener = f.listener == &listener ? nullptr : f.listener;
	if (const auto left = std::exchange(g->left, {})) left();
}
} // namespace Libs::Graphics

namespace {
void Completed(Flip& f) {
	f.completed = true;
	if (f.listener != nullptr) f.listener->Completed(f.token, DirectCompleteMode::Flip);
}
void Idle(size_t at) {
	const Flip f = g->flips[at];
	g->flips.erase(g->flips.begin() + static_cast<std::ptrdiff_t>(at));
	if (f.listener != nullptr) f.listener->Idle(f.token);
}

// All of it together, as the presenter has it.
struct Stage: World {
	Raw<WindowContext>               window;
	Raw<CommandScheduler>            scheduler;
	std::unique_ptr<GamescopeDirect> display;
	std::unique_ptr<FramePool>       pool;
	std::unique_ptr<LentFrames>      lent;
	std::unique_ptr<FrameDisplay>    screen;
	std::vector<Frame*>              held; // by the presenter
	int                              shown = 0, back = 0;
	double                           now   = 1000;

	Stage() {
		g = this;
		new (&(*window).graphic_ctx) GraphicContext();
		(void)(*scheduler).GetMasterSemaphore().NextTick();
		display = GamescopeDirect::Create(0);
		pool    = std::make_unique<FramePool>(*window, *scheduler);
		lent    = std::make_unique<LentFrames>((*window).graphic_ctx, *scheduler);
		pool->Initialize(3, kFormat);
		screen = std::make_unique<FrameDisplay>((*window).graphic_ctx, *scheduler, *pool, *display, [this] { shown++; });
		lent->SetBack([this](uint64_t flip) {
			const auto loan = loans.find(flip);
			CHECK(loan != loans.end() && !AtDisplay(loan->second)); // once, and not before the display is done
			CHECK(std::ranges::none_of(held, [&](const Frame* f) { return f->display == loan->second; }));
			loans.erase(loan);
			back++;
		});
	}
	~Stage() { // everybody is done
		while (!held.empty()) Release(held.size() - 1);
		while (!flips.empty()) {
			if (!flips[0].completed) Completed(flips[0]);
			Idle(0);
		}
		(*scheduler).Wait((*scheduler).CurrentTick());
		lent->Tick();
		CHECK(loans.empty());
		screen.reset();
		lent.reset();
		pool.reset();
		CHECK(images.empty() && buffers.empty());
		(*window).graphic_ctx.~GraphicContext();
		g = nullptr;
	}

	[[nodiscard]] uint64_t Draw(Frame& f) { return f.present_tick = (*scheduler).GetMasterSemaphore().NextTick(); }
	Frame* Copy() { // a frame of the pool's, with a picture that was drawn into it
		Frame* f = pool->Acquire(kSize, kFormat);
		CHECK(std::ranges::find(held, f) == held.end() && f->busy && gpu >= f->present_tick && (f->display == 0 || !AtDisplay(f->display)));
		f->Configure((*window).graphic_ctx, kSize, kFormat);
		CHECK((f->display != 0) == (usable && memory) || f->display != 0);
		(void)Draw(*f);
		held.push_back(f);
		return f;
	}
	Frame* Lend(uint32_t buffer) {
		const bool out  = std::ranges::any_of(loans, [buffer](const auto& loan) { return loan.second == buffer; });
		const auto flip = next_flip++;
		loans[flip]     = buffer;
		Frame* f        = lent->Lend({.buffer = buffer, .flip = flip, .address = 0x10000 * buffer, .size = 0x2000000, .extent = kSize, .format = kFormat});
		CHECK((f == nullptr) == (out || !whole));
		if (f == nullptr) {
			loans.erase(flip);
			return nullptr;
		}
		CHECK(f->busy && f->display == buffer && !AtDisplay(buffer) && images.count(f->image.image) == 1);
		held.push_back(f);
		return f;
	}
	void Release(size_t at) {
		Frame* f = held[at];
		held.erase(held.begin() + static_cast<std::ptrdiff_t>(at));
		pool->Release(f);
	}
	void Show(Frame& f) {
		if (!screen->Takes(kSize, kFormat) || f.display == 0) return;
		const size_t before = flips.size();
		CHECK(screen->Show(f, f.present_tick, true) == takes);
		CHECK(flips.size() == before + (takes ? 1 : 0));
	}
	void Vblank(double seconds = 1.0 / 60) {
		now += seconds;
		screen->Watch(now);
		lent->Tick();
	}
};

// The presenter, the GPU and the display at their own pace.
void Anything(int seed) {
	g_seed = seed;
	Stage s;
	s.random.seed(static_cast<unsigned>(seed));
	const int buffers = 2 + seed % 2;
	for (int step = 0; step < 1500; step++) {
		switch (s.random() % 9) {
			case 0: if (s.held.size() < 4) (void)s.Copy(); break;
			case 1: if (s.held.size() < 4) (void)s.Lend(1 + s.random() % buffers); break;
			case 2: if (!s.held.empty() && s.flips.size() < 5) s.Show(*s.held[s.random() % s.held.size()]); break;
			case 3: if (!s.held.empty()) s.Release(s.random() % s.held.size()); break;
			case 4: if (s.gpu < (*s.scheduler).CurrentTick() - 1) s.gpu++; break;
			case 5: // (a generator reads it)
				if (!s.held.empty()) (void)s.Draw(*s.held[s.random() % s.held.size()]);
				break;
			case 6: { // completed in order, but free in any
				const auto f = std::ranges::find_if(s.flips, [](const Flip& flip) { return !flip.completed; });
				if (f != s.flips.end()) Completed(*f);
				break;
			}
			case 7:
				if (s.flips.size() > 1) {
					if (const size_t at = s.random() % (s.flips.size() - 1); s.flips[at].completed) Idle(at);
				}
				break;
			case 8: s.Vblank(); break;
		}
		if (s.Percent(1)) s.takes = !s.takes;
		if (s.Percent(1)) s.lent->Forget(1 + s.random() % buffers); // (its buffers are registered anew)
		if (s.Percent(1)) s.pool->FreeScanOut();
	}
	s.takes = true;
}

// The display stops answering, wherever things are: it is not asked again, and all it has comes back, once. What it still says later is not listened to.
void NoAnswer(int seed) {
	g_seed = seed;
	Stage s;
	s.random.seed(static_cast<unsigned>(seed));
	Frame* a = s.Lend(1);
	s.Show(*a);
	Completed(s.flips[0]);
	Frame* made = s.Copy();
	s.Show(*made);
	s.Release(0); // `a`
	if (seed % 2 != 0) {
		Completed(s.flips[1]); // (the other one is shown, and the first not given back)
	}
	Frame* b = s.Lend(2);
	if (seed % 3 != 0) s.Show(*b);
	(void)s.Lend(1);
	CHECK(s.back == 0 && s.loans.size() == 2);
	s.gpu = seed % 5 == 0 ? 0 : s.gpu + 10;
	for (int i = 0; i < 300 && s.gpu == 0; i++) s.Vblank(); // the GPU is at it for five seconds: not the display's fault
	CHECK(s.usable);
	s.gpu += 10;
	for (int i = 0; i < 118; i++) s.Vblank();
	CHECK(s.usable && s.back == 0);
	for (int i = 0; i < 5; i++) s.Vblank();
	CHECK(!s.usable && s.back == 1 && s.loans.size() == 1); // the presenter has the other one still
	Frame* again = s.Lend(1);
	CHECK(again != nullptr && !s.screen->Takes(kSize, kFormat));
	while (!s.flips.empty()) { // it was only slow
		if (!s.flips[0].completed) Completed(s.flips[0]);
		Idle(0);
	}
	CHECK(s.back == 1 && s.loans.size() == 2);
	for (int i = 0; i < 200; i++) s.Vblank();
	while (!s.held.empty()) s.Release(0);
	CHECK(s.back == 3 && s.loans.empty());
}

// A picture is handed over in the very moment it is given up.
void OneMore() {
	g_seed = -5;
	Stage s;
	s.gpu    = 100;
	Frame* a = s.Lend(1);
	Frame* b = s.Lend(2);
	s.Show(*a);
	s.left = [&] {
		s.usable = true; // (that thread had asked just before)
		s.Show(*b);
		s.usable = false;
	};
	for (int i = 0; i < 130; i++) s.Vblank();
	CHECK(!s.usable && s.flips.size() == 2 && s.flips[1].listener != nullptr);
	s.Release(0), s.Release(0);
	CHECK(s.back == 2 && s.loans.empty());
	a = s.Lend(2);
	for (Flip& f: s.flips) Completed(f);
	Idle(0), Idle(0); // nobody waits for these
	CHECK(s.back == 2 && s.loans.size() == 1);
}

// It is not given up while it has nothing to say.
void NothingToAnswer() {
	g_seed = -2;
	Stage s;
	s.gpu    = 100;
	Frame* a = s.Lend(1);
	s.Show(*a);
	Completed(s.flips[0]);
	for (int i = 0; i < 1000; i++) s.Vblank(); // the title is paused: its last picture stays
	CHECK(s.usable && s.back == 0);
	s.now += 30; // nobody has looked for a while, and the next picture has only just been handed over
	Frame* b = s.Lend(2);
	s.Show(*b);
	s.Vblank();
	CHECK(s.usable);
	Completed(s.flips[1]);
	Idle(0);
	s.Release(0);
	CHECK(s.back == 1);
	for (int i = 0; i < 1000; i++) s.Vblank();
	CHECK(s.usable);
	// Answers that come slowly are answers.
	for (int i = 0; i < 20; i++) {
		s.Show(*b);
		s.Vblank(1.5);
		Completed(s.flips[1]);
		s.Vblank(1.5);
		Idle(0);
		s.Vblank(0.1);
	}
	CHECK(s.usable && s.shown == 22);
}

// A buffer comes back when the last of them all is done with it, whoever that is.
void TheLastOne() {
	g_seed = -3;
	for (int last = 0; last < 3; last++) {
		Stage  s;
		Frame* a = s.Lend(1);
		(void)s.Draw(*a); // the generator reads it
		s.Show(*a);
		s.Show(*a); // twice
		for (Flip& f: s.flips) Completed(f);
		if (last != 0) Idle(0), Idle(0);
		if (last != 1) s.Release(0);
		if (last != 2) s.gpu = 100;
		s.Vblank();
		CHECK(s.back == 0 && s.loans.size() == 1 && s.Lend(1) == nullptr);
		if (last == 0) Idle(0), CHECK(s.back == 0), Idle(0);
		if (last == 1) s.Release(0);
		if (last == 2) s.gpu = 100, CHECK(s.back == 0), s.Vblank();
		CHECK(s.back == 1 && s.loans.empty());
		CHECK(s.Lend(1) == a && a->image.image != nullptr); // the same one, still imported
	}
}

// The title takes its buffers away, or they are none that can be read as they are.
void Gone() {
	g_seed = -4;
	Stage s;
	s.gpu    = 100;
	Frame* a = s.Lend(1);
	s.Show(*a);
	Completed(s.flips[0]);
	CHECK(s.images.size() == 1);
	s.lent->Forget(1);
	CHECK(s.images.size() == 1 && s.Lend(2) != a);
	s.lent->Forget(3); // (never lent)
	s.lent->Forget(0);
	Idle(0);
	s.Release(0);
	CHECK(s.back == 1 && s.images.size() == 1); // `a`'s is gone
	CHECK(s.Lend(4) == a);                      // another one's now
	s.whole = false;
	CHECK(s.Lend(5) == nullptr && s.lent->Work());
	s.whole = true;
	CHECK(s.Lend(5) != nullptr);
}

// On 512 MiB VRAM (BC-250), scan-out frames are capped at 128 MiB (4 x 4K): no 5th VRAM allocation is attempted,
// only the overflow frame falls back, and the next free display image can be reused.
void Budget() {
	g_seed = -5;
	{
		World w;
		w.vram = 512ull << 20u; // 128 MiB FrameDisplay budget = 4 x 32,640 KiB
		g      = &w;
		Raw<WindowContext>    window;
		Raw<CommandScheduler> scheduler;
		new (&(*window).graphic_ctx) GraphicContext();
		(void)(*scheduler).GetMasterSemaphore().NextTick();
		auto                  display = GamescopeDirect::Create(0);
		auto                  pool    = std::make_unique<FramePool>(*window, *scheduler);
		pool->Initialize(4, kFormat);
		auto screen = std::make_unique<FrameDisplay>((*window).graphic_ctx, *scheduler, *pool, *display, [] {});
		CHECK(screen->Takes(kSize, kFormat) && screen->HasRoom(kSize));
		std::vector<Frame*> held;
		for (int i = 0; i < 4; i++) {
			Frame* f = pool->Acquire(kSize, kFormat);
			f->Configure((*window).graphic_ctx, kSize, kFormat);
			CHECK(f->display != 0);
			held.push_back(f);
		}
		CHECK(!screen->HasRoom(kSize) && !screen->Failed() && w.buffers.size() == 4);
		// Releasing one and acquiring again with a busy tick must reuse instead of speculatively growing past 4.
		held[0]->present_tick = w.gpu + 1;
		pool->Release(held[0]);
		Frame* reused = pool->Acquire(kSize, kFormat);
		CHECK(reused == held[0] && w.buffers.size() == 4 && !screen->Failed());
		held[0] = reused;
		// A 5th simultaneous frame exceeds the 128 MiB budget: refused cleanly without adding a 5th scan-out buffer.
		Frame* fifth = pool->Acquire(kSize, kFormat);
		fifth->Configure((*window).graphic_ctx, kSize, kFormat);
		CHECK(fifth->display == 0 && fifth->image.image != nullptr && !screen->Failed() && screen->Takes(kSize, kFormat));
		CHECK(w.buffers.size() == 4);
		pool->Release(fifth);
        pool->Release(held[1]);
        auto* next = pool->Acquire(kSize, kFormat);
        next->Configure((*window).graphic_ctx, kSize, kFormat);
        CHECK(next == held[1] && next->display != 0 && w.buffers.size() == 4);
		for (Frame* f: held) pool->Release(f);
		pool->FreeScanOut();
		CHECK(w.buffers.empty() && screen->HasRoom(kSize));
		screen.reset();
		pool.reset();
		CHECK(w.images.empty() && w.buffers.empty());
		(*window).graphic_ctx.~GraphicContext();
		g = nullptr;
	}
}
} // namespace

int main() {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyImageView = [](VkDevice, VkImageView, const VkAllocationCallbacks*) {};
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat, VkFormatProperties* all) {
		all->optimalTilingFeatures = ~VkFormatFeatureFlags {0};
	};
	std::freopen("/dev/null", "w", stderr); // (their own lines)
	for (int seed = 0; seed < 400; seed++) Anything(seed);
	for (int seed = 0; seed < 30; seed++) NoAnswer(seed);
	OneMore();
	NothingToAnswer();
	TheLastOne();
	Gone();
	Budget();
	std::puts("FrameDisplayTests: ok");
	return 0;
}
