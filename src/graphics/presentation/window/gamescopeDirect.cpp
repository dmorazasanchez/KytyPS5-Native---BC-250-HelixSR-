#include "graphics/presentation/window/gamescopeDirect.h"

#include <cstdio>

#if defined(KYTY_GAMESCOPE_DIRECT) && KYTY_GAMESCOPE_DIRECT
#include "common/profiler.h"
#include "common/threads.h"
#include "graphics/presentation/displayVblank.h"
#include "graphics/presentation/window/flipPacer.h"
#include "graphics/presentation/window/standingLine.h"

#include "gamescope-swapchain-client.h"
#include "linux-dmabuf-v1-client.h"
#include "linux-drm-syncobj-v1-client.h"
#include "presentation-time-client.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <drm/drm.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>
#include <vulkan/vulkan_core.h>
#include <wayland-client.h>
#include <xcb/shape.h>
#include <xcb/xcb.h>
#endif

namespace Libs::Graphics {

#if defined(KYTY_GAMESCOPE_DIRECT) && KYTY_GAMESCOPE_DIRECT

namespace {

// The layout the PS5's GPU writes a display buffer in, which the display chip reads as it is (directPresent.cpp).
constexpr uint64_t kModifier = 0x0200000000801b02ull;

constexpr uint32_t Fourcc(char a, char b, char c, char d) {
	return static_cast<uint32_t>(a) | static_cast<uint32_t>(b) << 8u | static_cast<uint32_t>(c) << 16u | static_cast<uint32_t>(d) << 24u;
}

// A buffer's format: Kyty's code (directPresent.h), what the display calls it, and the Vulkan format gamescope is told.
struct Format {
	uint8_t  code;
	uint32_t fourcc;
	VkFormat vk;
};
constexpr std::array<Format, 6> kFormats {{
    {kDirect888, Fourcc('X', 'R', '2', '4'), VK_FORMAT_B8G8R8A8_UNORM},
    {kDirect888 | kDirectRedFirst, Fourcc('X', 'B', '2', '4'), VK_FORMAT_R8G8B8A8_UNORM},
    {kDirect101010, Fourcc('X', 'R', '3', '0'), VK_FORMAT_A2R10G10B10_UNORM_PACK32},
    {kDirect101010 | kDirectRedFirst, Fourcc('X', 'B', '3', '0'), VK_FORMAT_A2B10G10R10_UNORM_PACK32},
    {kDirect888 | kDirectAlpha, Fourcc('A', 'R', '2', '4'), VK_FORMAT_B8G8R8A8_UNORM},
    {kDirect888 | kDirectRedFirst | kDirectAlpha, Fourcc('A', 'B', '2', '4'), VK_FORMAT_R8G8B8A8_UNORM},
}};
constexpr uint8_t kHudBgra = kDirect888 | kDirectAlpha;
constexpr uint8_t kHudRgba = kDirect888 | kDirectRedFirst | kDirectAlpha;

const Format* FormatOf(uint8_t code) {
	const auto it = std::find_if(kFormats.begin(), kFormats.end(), [code](const Format& f) { return f.code == code; });
	return it != kFormats.end() ? &*it : nullptr;
}

// Pictures between two summary lines (20 s at 30 a second).
constexpr size_t kSummaryEvery = 600;

// With VRR gamescope hands a flip to the display this long before the time it is given: the 1.65 ms it keeps for the
// driver and what its own last flips took (vblankmanager.cpp, VRRWakeupOffset), less the time this one takes. Measured.
constexpr int64_t kAhead = 1'800'000;
// Whether a second showing is needed is decided this long before it, for gamescope to have it in time.
constexpr int64_t kDecide = 2'500'000;
// From giving a picture to Kyty's Vulkan swapchain to the time a flip for it would have had.
constexpr int64_t kVulkan = 3'000'000;

constexpr uint32_t Hi(uint64_t v) { return static_cast<uint32_t>(v >> 32u); }
constexpr uint32_t Lo(uint64_t v) { return static_cast<uint32_t>(v); }
constexpr uint64_t U64(uint32_t hi, uint32_t lo) { return static_cast<uint64_t>(hi) << 32u | lo; }

int64_t MonotonicNs() {
	timespec ts {};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

double Ms(int64_t ns) { return static_cast<double>(ns) / 1e6; }

bool Set(const char* name, char value) {
	const char* v = std::getenv(name);
	return v != nullptr && v[0] == value && v[1] == '\0';
}

// The kernel's timeline objects (syncobj): a counter two processes share. A point is reached once its number is
// signalled, by the CPU here and by gamescope at its side.
int Drm(int fd, unsigned long request, void* arg) {
	int r = 0;
	do {
		r = ::ioctl(fd, request, arg);
	} while (r == -1 && (errno == EINTR || errno == EAGAIN));
	return r;
}
bool SignalPoint(int drm, uint32_t handle, uint64_t point) {
	drm_syncobj_timeline_array a {};
	a.handles       = reinterpret_cast<uint64_t>(&handle);
	a.points        = reinterpret_cast<uint64_t>(&point);
	a.count_handles = 1;
	return Drm(drm, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &a) == 0;
}
bool Reached(int drm, uint32_t handle, uint64_t point) {
	uint64_t                   now = 0;
	drm_syncobj_timeline_array a {};
	a.handles       = reinterpret_cast<uint64_t>(&handle);
	a.points        = reinterpret_cast<uint64_t>(&now);
	a.count_handles = 1;
	return Drm(drm, DRM_IOCTL_SYNCOBJ_QUERY, &a) == 0 && now >= point;
}
bool NotifyPoint(int drm, uint32_t handle, uint64_t point, int event_fd) {
	drm_syncobj_eventfd e {};
	e.handle = handle;
	e.point  = point;
	e.fd     = event_fd;
	return Drm(drm, DRM_IOCTL_SYNCOBJ_EVENTFD, &e) == 0;
}

// Any GPU's render node will do: the timelines are not tied to one.
int OpenRenderNode() {
	for (int i = 128; i < 136; i++) {
		const std::string path = "/dev/dri/renderD" + std::to_string(i);
		if (const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC); fd >= 0) {
			return fd;
		}
	}
	return -1;
}

xcb_atom_t Atom(xcb_connection_t* conn, const char* name) {
	auto* reply = xcb_intern_atom_reply(conn, xcb_intern_atom(conn, 0, static_cast<uint16_t>(std::strlen(name)), name), nullptr);
	const xcb_atom_t atom = reply != nullptr ? reply->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
	std::free(reply);
	return atom;
}

} // namespace

struct GamescopeDirect::Impl {
	struct Timeline {
		uint32_t                          handle = 0;
		wp_linux_drm_syncobj_timeline_v1* proxy  = nullptr;
	};
	struct Buffer {
		wl_buffer* buffer = nullptr;
		Timeline   acquire;     // point n: the GPU is done with the picture of the buffer's n-th commit
		Timeline   release;     // point n: the display has let go of it, or the same buffer was committed again
		uint64_t   point  = 0;  // of the last commit
		uint32_t   id     = 0;
		uint8_t    format = 0;
	};
	// A window's content, taken from here instead of from the X server.
	struct Surface {
		uint32_t                         window    = 0;
		wl_surface*                      surface   = nullptr;
		gamescope_swapchain*             swapchain = nullptr;
		wp_linux_drm_syncobj_surface_v1* sync      = nullptr;
		uint8_t                          format    = 0; // gamescope was told so
	};
	// A flip, from Present until the display has let go of its buffer. The two events come in either order (a dropped
	// picture's buffer is free first); VideoOut always sees complete before idle.
	struct Flip {
		Impl*    owner     = nullptr;
		uint64_t token     = 0;
		uint32_t buffer    = 0;
		uint32_t timeline  = 0;     // when the GPU is through with its picture, as Picture's
		uint64_t ready     = 0;
		uint64_t point     = 0;     // of its last commit, the repeats' too
		int64_t  hold_ns   = 0;     // the one before it stays that long
		int64_t  ready_ns  = 0;     // when it was handed over
		int64_t  asked_ns  = 0;     // when the display is to get it; 0: as soon as it can
		int64_t  sent_ns   = 0;     // when gamescope got it
		int64_t  told_ns   = 0;     // when gamescope expects it on the screen
		bool     varies    = false;
		bool     async     = false;
		bool     sent      = false; // to gamescope; else it waits here for the one before it to be on the screen
		bool     passed    = false; // it is not sent any more, newer ones wait
		bool     completed = false;
		bool     released  = false;

		Listener* listener = nullptr;
	};

	wl_display*                      display   = nullptr;
	wl_registry*                     registry  = nullptr;
	wl_compositor*                   compositor = nullptr;
	zwp_linux_dmabuf_v1*             dmabuf    = nullptr;
	wp_presentation*                 presentation = nullptr;
	wp_linux_drm_syncobj_manager_v1* sync      = nullptr;
	gamescope_swapchain_factory_v2*  factory   = nullptr;
	std::vector<uint32_t>            shown_formats; // DRM formats gamescope takes with kModifier

	xcb_connection_t* conn      = nullptr;
	uint32_t          server_id = 0; // which of gamescope's X servers the window is on
	xcb_atom_t        opacity   = XCB_ATOM_NONE;
	int               drm       = -1;
	int               wake_fd    = -1; // stop, or requests that did not fit the socket
	int               release_fd = -1; // counts release points reached
	int               timer_fd   = -1; // for `plan.look` and `plan.last`

	std::atomic<uint32_t> win_w {0};
	std::atomic<uint32_t> win_h {0};
	std::atomic<uint64_t> msc {0};
	std::atomic<uint32_t> in_flight {0};
	std::atomic<bool>     disabled {false};
	std::atomic<bool>     lost {false};
	std::atomic<bool>     stop {false};

	// Leaf lock: a commit's requests go out together under it, in the order VideoOut queues flips.
	mutable std::mutex                    mutex;
	uint64_t                              serial  = 0;
	uint32_t                              next_id = 0;
	std::unordered_map<uint32_t, Buffer>  buffers;
	std::vector<Buffer>                   leaving; // removed, but perhaps still on the display
	std::vector<Timeline>                 timelines; // of others (AddTimeline); an identifier is its place here, from 1
	std::vector<std::unique_ptr<Flip>>    flips;   // in the order they are shown
	Surface                               main;
	Surface                               hud;
	uint32_t                              hud_queued = 0; // a buffer that waits for the next flip
	bool                                  hud_shown  = false;
	bool                                  release_events = true; // else the event thread looks every millisecond

	// When each picture is on the screen, and when the next one goes there. One flip at a time is with gamescope: the
	// time of the next is counted from the moment the one before it really appeared. Under mutex.
	Flip*                                        shown    = nullptr; // on the screen
	Flip*                                        coming   = nullptr; // sent, the next one there
	int64_t                                      shown_ns = 0;       // since when
	int64_t                                      left_ns  = 0; // the last one went then, and the one that took its place is not known yet
	Libs::VideoOut::DisplayVblank::Controller    screen;
	int64_t                                      refresh_ns = 16'666'667; // the display's shortest, as gamescope says
	FlipPacer                                    pacer {!Set("KYTY_DIRECT_PRESENT_REPEAT", '0')};
	FlipPacer::Plan                              plan;          // for the picture on the screen
	int                                          lasts = 0;     // how often it may be shown again for want of a next one
	bool                                         yielded = false; // Kyty's Vulkan swapchain shows pictures: nothing is repeated over them
	int64_t                                      vulkan_ns = 0;   // when it gave gamescope its last one
	StandingLine                                 line;            // of the listeners' pictures
	bool                                         broken  = false; // a flip could not be sent

	// For the summary line. Under mutex.
	std::vector<int64_t> stays;          // how long each picture was on the screen
	std::vector<int64_t> waits;          // ... and had been ready before
	uint32_t             dropped     = 0;
	uint32_t             repeats     = 0;
	uint32_t             others      = 0; // refreshes that others asked for, in place of a repeat
	uint32_t             follows     = 0; // pictures that the display followed
	uint32_t             hud_commits = 0;
	std::FILE*           trace       = nullptr; // KYTY_DIRECT_TRACE=<file>: a line a picture

	// Who hears of a flip: its listener, else the callbacks. The calls come one at a time, under callback_mutex.
	struct Told {
		uint64_t  token    = 0;
		Listener* listener = nullptr;
	};
	std::mutex             callback_mutex;
	DirectPresentCallbacks callbacks;
	void TellCompleted(const Told& told, uint64_t msc_now, int64_t at_ns, DirectCompleteMode mode) const {
		if (told.listener != nullptr) {
			told.listener->Completed(told.token, mode);
		} else if (callbacks.complete) {
			callbacks.complete(told.token, msc_now, static_cast<uint64_t>(at_ns) / 1000u, mode);
		}
	}
	void TellIdle(const Told& told) const {
		if (told.listener != nullptr) {
			told.listener->Idle(told.token);
		} else if (callbacks.idle) {
			callbacks.idle(told.token);
		}
	}
	std::thread            thread;

	Impl() = default;
	~Impl();
	KYTY_CLASS_NO_COPY(Impl);

	bool     Connect(std::string* missing);
	bool     MakeSurface(Surface& s, uint32_t window);
	bool     MakeHud();
	bool     MakeTimeline(Timeline& t);
	void     FreeTimeline(Timeline& t);
	void     FreeBuffer(Buffer& b);
	uint32_t Add(const DirectSurface& surface);
	// Also one that was removed while the display still shows it. Under mutex.
	[[nodiscard]] Buffer* Find(uint32_t id) {
		if (const auto it = buffers.find(id); it != buffers.end()) {
			return &it->second;
		}
		const auto it = std::find_if(leaving.begin(), leaving.end(), [id](const Buffer& b) { return b.id == id; });
		return it != leaving.end() ? &*it : nullptr;
	}
	void     RemoveLocked(uint32_t id);
	void     SweepLocked();
	void     TimingLocked(Surface& s, uint64_t target);
	bool     AttachLocked(Surface& s, Buffer& b, uint32_t timeline = 0, uint64_t ready = 0);
	void     CommitHudLocked(uint64_t target);
	bool     CommitLocked(Flip& f, int64_t time, bool again);
	void     SendLocked(Flip& f);
	void     SendNextLocked();
	void     RepeatLocked(int64_t time);
	void     SettleLocked(int64_t now);
	void     ArmLocked();
	void     CancelLocked();
	[[nodiscard]] FlipPacer::Display Screen(bool varies) const {
		return {.shortest = screen.Shortest() != 0 ? screen.Shortest() : refresh_ns,
		        .longest  = !varies ? 0 : screen.Longest() != 0 ? screen.Longest() : 1'000'000'000 / 48};
	}
	void     FlushLocked();
	void     SummaryLocked();

	void Run();
	void WindowEvents();
	void OnTimer();
	void OnReleases();
	void DropUnsent();
	void OnLost();
	void Complete(Flip* flip, int64_t at_ns, DirectCompleteMode mode);
};

// ---- setting up -----------------------------------------------------------------------------------------------------

bool GamescopeDirect::Impl::Connect(std::string* missing) {
	const char* name = std::getenv("GAMESCOPE_WAYLAND_DISPLAY");
	if (name == nullptr || name[0] == '\0') {
		*missing = "not under gamescope";
		return false;
	}
	display = wl_display_connect(name);
	if (display == nullptr) {
		*missing = "no connection to gamescope";
		return false;
	}
	static constexpr zwp_linux_dmabuf_v1_listener dmabuf_events {
	    .format   = [](void*, zwp_linux_dmabuf_v1*, uint32_t) {},
	    .modifier = [](void* self, zwp_linux_dmabuf_v1*, uint32_t format, uint32_t hi, uint32_t lo) {
		    if (U64(hi, lo) == kModifier) {
			    static_cast<Impl*>(self)->shown_formats.push_back(format);
		    }
	    }};
	static constexpr wp_presentation_listener presentation_events {.clock_id = [](void*, wp_presentation*, uint32_t) {}};
	static constexpr wl_registry_listener     registry_events {
	    .global =
	        [](void* self, wl_registry* r, uint32_t id, const char* interface, uint32_t version) {
		        auto&      d  = *static_cast<Impl*>(self);
		        const auto is = [interface](const wl_interface& i) { return std::strcmp(interface, i.name) == 0; };
		        if (is(wl_compositor_interface) && version >= 4) {
			        d.compositor = static_cast<wl_compositor*>(wl_registry_bind(r, id, &wl_compositor_interface, 4));
		        } else if (is(zwp_linux_dmabuf_v1_interface) && version >= 3) {
			        d.dmabuf = static_cast<zwp_linux_dmabuf_v1*>(wl_registry_bind(r, id, &zwp_linux_dmabuf_v1_interface, 3));
			        zwp_linux_dmabuf_v1_add_listener(d.dmabuf, &dmabuf_events, &d);
		        } else if (is(wp_presentation_interface)) {
			        d.presentation = static_cast<wp_presentation*>(wl_registry_bind(r, id, &wp_presentation_interface, 1));
			        wp_presentation_add_listener(d.presentation, &presentation_events, &d);
		        } else if (is(wp_linux_drm_syncobj_manager_v1_interface)) {
			        d.sync = static_cast<wp_linux_drm_syncobj_manager_v1*>(
			            wl_registry_bind(r, id, &wp_linux_drm_syncobj_manager_v1_interface, 1));
		        } else if (is(gamescope_swapchain_factory_v2_interface) && version >= 2) {
			        d.factory = static_cast<gamescope_swapchain_factory_v2*>(
			            wl_registry_bind(r, id, &gamescope_swapchain_factory_v2_interface, 2));
		        }
	        },
	    .global_remove = [](void*, wl_registry*, uint32_t) {}};
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_events, this);
	// The globals, then the formats of the one bound then.
	if (wl_display_roundtrip(display) < 0 || wl_display_roundtrip(display) < 0) {
		*missing = "no answer from gamescope";
		return false;
	}
	if (compositor == nullptr || dmabuf == nullptr || presentation == nullptr) {
		*missing = "gamescope lacks a common Wayland protocol";
	} else if (factory == nullptr) {
		*missing = "gamescope is older than 3.17 (gamescope_swapchain version 2)";
	} else if (sync == nullptr) {
		*missing = "gamescope has no explicit sync";
	} else if (shown_formats.empty()) {
		*missing = "the display does not take the PS5's picture layout";
	} else if (drm = OpenRenderNode(); drm < 0) {
		*missing = "no render node";
	} else if (wake_fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), release_fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK),
	           timer_fd = ::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	           wake_fd < 0 || release_fd < 0 || timer_fd < 0) {
		*missing = "no eventfd";
	}
	return missing->empty();
}

bool GamescopeDirect::Impl::MakeSurface(Surface& s, uint32_t window) {
	static constexpr gamescope_swapchain_listener events {
	    .past_present_timing = [](void*, gamescope_swapchain*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
	                              uint32_t, uint32_t) {},
	    .refresh_cycle       = [](void*, gamescope_swapchain*, uint32_t, uint32_t) {},
	    // Another swapchain shows the window now (Kyty's Vulkan one); the next commit here takes it back.
	    .retired             = [](void*, gamescope_swapchain*) {},
	    // (Its own plan. When a picture really appears is told by the display: SettleLocked.)
	    .present_timing      = [](void*, gamescope_swapchain*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {},
	    .timing_properties   = [](void*, gamescope_swapchain*, uint32_t, uint32_t, uint32_t, uint32_t) {}};
	s.window    = window;
	s.surface   = wl_compositor_create_surface(compositor);
	s.swapchain = gamescope_swapchain_factory_v2_create_swapchain_with_timing(factory, s.surface);
	gamescope_swapchain_add_listener(s.swapchain, &events, this);
	s.sync = wp_linux_drm_syncobj_manager_v1_get_surface(sync, s.surface);
	return s.surface != nullptr && s.swapchain != nullptr && s.sync != nullptr;
}

// The HUD's window: gamescope puts the content of a window that calls itself Steam's overlay on the display's overlay
// plane. The plane's size comes from the buffer, so the window is as wide as the screen (which tells gamescope that it
// is the overlay and not a notification) but a few lines high: Xwayland keeps a picture of every window it shows.
bool GamescopeDirect::Impl::MakeHud() {
	// Only the overlay of gamescope's first X server is shown (Steam's own is there too in a Steam session).
	const auto has_format = [this](uint8_t code) {
		return std::find(shown_formats.begin(), shown_formats.end(), FormatOf(code)->fourcc) != shown_formats.end();
	};
	if (server_id != 0 || (!has_format(kHudBgra) && !has_format(kHudRgba))) {
		return false;
	}
	const auto* shape = xcb_get_extension_data(conn, &xcb_shape_id);
	const auto  steam = Atom(conn, "STEAM_OVERLAY");
	if (shape == nullptr || shape->present == 0 || steam == XCB_ATOM_NONE || opacity == XCB_ATOM_NONE) {
		return false;
	}
	const auto*        screen    = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
	const xcb_window_t window    = xcb_generate_id(conn);
	const uint32_t     values[1] = {screen->black_pixel};
	constexpr char     kName[]   = "Kyty HUD";
	const uint32_t     one = 1, hidden = 0;
	const auto created = xcb_create_window_checked(conn, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, screen->width_in_pixels, 16, 0,
	                                               XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL, values);
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, sizeof(kName) - 1, kName);
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, window, steam, XCB_ATOM_CARDINAL, 32, 1, &one);
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, window, opacity, XCB_ATOM_CARDINAL, 32, 1, &hidden);
	// Empty: the pointer reaches the game's window below.
	xcb_shape_rectangles(conn, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED, window, 0, 0, 0, nullptr);
	xcb_map_window(conn, window);
	if (xcb_generic_error_t* error = xcb_request_check(conn, created); error != nullptr) {
		std::free(error);
		return false;
	}
	return MakeSurface(hud, window);
}

bool GamescopeDirect::Impl::MakeTimeline(Timeline& t) {
	drm_syncobj_create create {};
	if (Drm(drm, DRM_IOCTL_SYNCOBJ_CREATE, &create) != 0) {
		return false;
	}
	t.handle = create.handle;
	drm_syncobj_handle share {};
	share.handle = t.handle;
	share.fd     = -1;
	if (Drm(drm, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &share) != 0) {
		FreeTimeline(t);
		return false;
	}
	t.proxy = wp_linux_drm_syncobj_manager_v1_import_timeline(sync, share.fd); // (libwayland sends a copy of the descriptor)
	::close(share.fd);
	return true;
}

void GamescopeDirect::Impl::FreeTimeline(Timeline& t) {
	if (t.proxy != nullptr) {
		wp_linux_drm_syncobj_timeline_v1_destroy(t.proxy);
	}
	if (t.handle != 0) {
		drm_syncobj_destroy destroy {};
		destroy.handle = t.handle;
		(void)Drm(drm, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
	}
	t = {};
}

void GamescopeDirect::Impl::FreeBuffer(Buffer& b) {
	if (b.buffer != nullptr) {
		wl_buffer_destroy(b.buffer);
		b.buffer = nullptr;
	}
	FreeTimeline(b.acquire);
	FreeTimeline(b.release);
}

// Gives gamescope a buffer's memory, once: it makes a framebuffer of the display's from it.
uint32_t GamescopeDirect::Impl::Add(const DirectSurface& s) {
	const Format* format = FormatOf(s.depth);
	if (lost.load() || s.dmabuf_fd < 0 || format == nullptr ||
	    std::find(shown_formats.begin(), shown_formats.end(), format->fourcc) == shown_formats.end()) {
		return 0;
	}
	// As for a DRI3 pixmap: whole 64 KiB blocks (128x128 at 4 bytes a pixel), the last row of blocks included.
	const uint64_t rows = (static_cast<uint64_t>(s.height) + 127u) & ~uint64_t {127};
	const uint64_t need = s.offset + static_cast<uint64_t>(s.stride) * rows;
	const off_t    size = ::lseek(s.dmabuf_fd, 0, SEEK_END);
	if (s.width == 0 || s.height == 0 || s.width > 0x4000u || s.height > 0x4000u || s.stride % 512u != 0 || s.stride < s.width * 4u ||
	    s.offset % 0x10000u != 0 || s.offset > 0xffffffffu || (size > 0 && need > static_cast<uint64_t>(size))) {
		std::fprintf(stderr, "direct present: buffer %ux%u stride %u offset 0x%llx (needs 0x%llx bytes, has 0x%llx) cannot be scanned out\n",
		             s.width, s.height, s.stride, static_cast<unsigned long long>(s.offset), static_cast<unsigned long long>(need),
		             static_cast<unsigned long long>(size));
		return 0;
	}
	// The answer is waited for on a queue of its own, beside the event thread's.
	struct Answer {
		wl_buffer* buffer = nullptr;
		bool       done   = false;
	} answer;
	static constexpr zwp_linux_buffer_params_v1_listener events {
	    .created =
	        [](void* a, zwp_linux_buffer_params_v1*, wl_buffer* made) {
		        *static_cast<Answer*>(a) = {made, true};
	        },
	    .failed = [](void* a, zwp_linux_buffer_params_v1*) { static_cast<Answer*>(a)->done = true; }};
	wl_event_queue* queue = wl_display_create_queue(display);
	auto*           maker = static_cast<zwp_linux_dmabuf_v1*>(wl_proxy_create_wrapper(dmabuf));
	wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(maker), queue);
	auto* params = zwp_linux_dmabuf_v1_create_params(maker);
	wl_proxy_wrapper_destroy(maker);
	zwp_linux_buffer_params_v1_add_listener(params, &events, &answer);
	zwp_linux_buffer_params_v1_add(params, s.dmabuf_fd, 0, static_cast<uint32_t>(s.offset), s.stride, Hi(kModifier), Lo(kModifier));
	zwp_linux_buffer_params_v1_create(params, static_cast<int32_t>(s.width), static_cast<int32_t>(s.height), format->fourcc, 0);
	while (!answer.done && wl_display_roundtrip_queue(display, queue) >= 0) {
	}
	zwp_linux_buffer_params_v1_destroy(params);
	Buffer b;
	b.buffer = answer.buffer;
	b.format = s.depth;
	if (b.buffer != nullptr) {
		// Explicit sync says when the buffer is free; this event is not needed, but must land somewhere.
		static constexpr wl_buffer_listener ignore {.release = [](void*, wl_buffer*) {}};
		wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(b.buffer), nullptr);
		wl_buffer_add_listener(b.buffer, &ignore, nullptr);
	}
	wl_event_queue_destroy(queue);
	if (b.buffer == nullptr || !MakeTimeline(b.acquire) || !MakeTimeline(b.release)) {
		std::fprintf(stderr, "direct present: gamescope refused a %ux%u %.4s buffer (stride %u, offset 0x%llx)\n", s.width, s.height,
		             reinterpret_cast<const char*>(&format->fourcc), s.stride, static_cast<unsigned long long>(s.offset));
		FreeBuffer(b);
		return 0;
	}
	std::lock_guard lock(mutex);
	const uint32_t  id = ++next_id;
	b.id               = id;
	buffers.emplace(id, b);
	struct stat st {};
	(void)::fstat(s.dmabuf_fd, &st);
	std::fprintf(stderr, "direct present: buffer %u: %ux%u %.4s stride %u offset 0x%llx, dma-buf inode %llu (%llu KiB)\n", id, s.width,
	             s.height, reinterpret_cast<const char*>(&format->fourcc), s.stride, static_cast<unsigned long long>(s.offset),
	             static_cast<unsigned long long>(st.st_ino), static_cast<unsigned long long>(size > 0 ? size / 1024 : 0));
	return id;
}

void GamescopeDirect::Impl::RemoveLocked(uint32_t id) {
	const auto it = buffers.find(id);
	if (it == buffers.end()) {
		return;
	}
	leaving.push_back(it->second);
	buffers.erase(it);
	SweepLocked();
	FlushLocked();
}

// What was removed goes once the display has let go of it. (A buffer that no other picture follows stays.)
void GamescopeDirect::Impl::SweepLocked() {
	std::erase_if(leaving, [this](Buffer& b) {
		const bool waits = std::any_of(flips.begin(), flips.end(), [&b](const auto& f) { return !f->sent && f->buffer == b.id; });
		if (waits || (b.point != 0 && !Reached(drm, b.release.handle, b.point))) {
			return false;
		}
		FreeBuffer(b);
		return true;
	});
}

GamescopeDirect::Impl::~Impl() {
	{
		std::lock_guard lock(callback_mutex); // (waits for a callback in progress)
		callbacks = {};
	}
	if (thread.joinable()) {
		stop.store(true);
		(void)::eventfd_write(wake_fd, 1);
		thread.join();
	}
	if (display != nullptr) {
		// gamescope drops what is this client's when the connection ends; the window shows its own content again.
		for (auto& [id, b]: buffers) {
			FreeBuffer(b);
		}
		for (auto& b: leaving) {
			FreeBuffer(b);
		}
		for (auto& t: timelines) {
			FreeTimeline(t);
		}
		wl_display_flush(display);
		wl_display_disconnect(display);
	}
	if (conn != nullptr) {
		xcb_disconnect(conn);
	}
	for (const int fd: {drm, wake_fd, release_fd, timer_fd}) {
		if (fd >= 0) {
			::close(fd);
		}
	}
	if (trace != nullptr) {
		std::fclose(trace);
	}
}

// ---- showing --------------------------------------------------------------------------------------------------------

// Everything of a commit but what differs between a picture and the HUD. Without a timeline the GPU is through with the picture: its end-of-pipe event, or
// the scheduler's tick, came before this call.
bool GamescopeDirect::Impl::AttachLocked(Surface& s, Buffer& b, uint32_t timeline, uint64_t ready) {
	const uint64_t point = b.point + 1;
	if (timeline == 0 && !SignalPoint(drm, b.acquire.handle, point)) {
		return false;
	}
	b.point = point;
	// The last one to say so shows the window: Kyty's Vulkan swapchain did if it presented meanwhile.
	gamescope_swapchain_override_window_content(s.swapchain, server_id, s.window);
	if (s.format != b.format) {
		s.format = b.format;
		gamescope_swapchain_swapchain_feedback(s.swapchain, 2, FormatOf(b.format)->vk, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
		                                       (b.format & kDirectAlpha) != 0 ? VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR
		                                                                      : VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
		                                       VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, VK_TRUE, "Kyty");
	}
	if (timeline != 0) {
		wp_linux_drm_syncobj_surface_v1_set_acquire_point(s.sync, timelines[timeline - 1].proxy, Hi(ready), Lo(ready));
	} else {
		wp_linux_drm_syncobj_surface_v1_set_acquire_point(s.sync, b.acquire.proxy, Hi(point), Lo(point));
	}
	wp_linux_drm_syncobj_surface_v1_set_release_point(s.sync, b.release.proxy, Hi(point), Lo(point));
	wl_surface_attach(s.surface, b.buffer, 0, 0);
	wl_surface_damage_buffer(s.surface, 0, 0, INT32_MAX, INT32_MAX);
	return true;
}

void GamescopeDirect::Impl::FlushLocked() {
	if (wl_display_flush(display) < 0 && errno == EAGAIN) {
		(void)::eventfd_write(wake_fd, 1); // the event thread sends the rest
	}
}

// The time of the next commit: gamescope gives the picture to the display so that it can be there at `target`.
void GamescopeDirect::Impl::TimingLocked(Surface& s, uint64_t target) {
	++serial;
	gamescope_swapchain_set_present_timing(s.swapchain, Hi(serial), Lo(serial), Hi(target), Lo(target), 0);
}

void GamescopeDirect::Impl::CommitHudLocked(uint64_t target) {
	const auto it = buffers.find(std::exchange(hud_queued, 0));
	if (it == buffers.end() || hud.surface == nullptr || !AttachLocked(hud, it->second)) {
		return;
	}
	gamescope_swapchain_set_present_mode(hud.swapchain, VK_PRESENT_MODE_MAILBOX_KHR);
	TimingLocked(hud, target);
	wl_surface_commit(hud.surface);
	hud_commits++;
	if (!std::exchange(hud_shown, true)) {
		const uint32_t opaque = 0xffffffffu;
		xcb_change_property(conn, XCB_PROP_MODE_REPLACE, hud.window, opacity, XCB_ATOM_CARDINAL, 32, 1, &opaque);
		xcb_flush(conn);
	}
}

// Gives gamescope a flip, for the display to get it at `time` (0: as soon as it can). `again`: its picture is on the screen.
bool GamescopeDirect::Impl::CommitLocked(Flip& f, int64_t time, bool again) {
	static constexpr wp_presentation_feedback_listener events {
	    .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) {},
	    .presented =
	        [](void* data, struct wp_presentation_feedback* feedback, uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec, uint32_t refresh, uint32_t,
	           uint32_t, uint32_t) {
		        wp_presentation_feedback_destroy(feedback);
		        auto* flip = static_cast<Flip*>(data);
		        if (refresh != 0) {
			        std::lock_guard lock(flip->owner->mutex);
			        flip->owner->refresh_ns = refresh;
		        }
		        flip->owner->Complete(flip, static_cast<int64_t>(U64(sec_hi, sec_lo)) * 1'000'000'000 + nsec, DirectCompleteMode::Flip);
	        },
	    .discarded =
	        [](void* data, struct wp_presentation_feedback* feedback) {
		        wp_presentation_feedback_destroy(feedback);
		        auto* flip = static_cast<Flip*>(data);
		        flip->owner->Complete(flip, 0, DirectCompleteMode::Skip);
	        }};
	Buffer* b = Find(f.buffer);
	if (b == nullptr) {
		return false;
	}
	const uint64_t target = time > 0 ? static_cast<uint64_t>(time + (f.varies ? kAhead : 0)) : 0;
	CommitHudLocked(target);
	if (!AttachLocked(main, *b, f.timeline, f.ready)) {
		return false;
	}
	f.point = b->point;
	gamescope_swapchain_set_present_mode(main.swapchain, f.async ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR);
	TimingLocked(main, target);
	if (!again) {
		wp_presentation_feedback_add_listener(wp_presentation_feedback(presentation, main.surface), &events, &f);
	}
	wl_surface_commit(main.surface);
	if (release_events && !NotifyPoint(drm, b->release.handle, b->point, release_fd)) {
		std::fprintf(stderr, "direct present: the kernel gives no event for a release point (error %d), looking every millisecond\n", errno);
		release_events = false;
		(void)::eventfd_write(wake_fd, 1);
	}
	return true;
}

void GamescopeDirect::Impl::SendLocked(Flip& f) {
	int64_t time = 0;
	if (vulkan_ns > shown_ns && !f.async) {
		// The one before it came through Vulkan, and has its time on the screen too. It appears a little after it was given.
		time = vulkan_ns + f.hold_ns + (f.varies ? kVulkan : refresh_ns / 2);
		time = time > MonotonicNs() ? time : 0;
	} else if (shown != nullptr && !f.async) {
		// (The plan is for the time a picture stays that the last flip asked for.)
		time = f.hold_ns == shown->hold_ns && f.varies == shown->varies ? plan.next : FlipPacer::After(shown_ns, f.hold_ns, Screen(f.varies));
	}
	coming     = &f;
	f.sent     = true;
	f.asked_ns = time;
	f.sent_ns  = MonotonicNs();
	broken     = !CommitLocked(f, time, false) || broken;
	pacer.Flipped(std::max(time, MonotonicNs() + FlipPacer::kLead));
	CancelLocked();
}

void GamescopeDirect::Impl::SendNextLocked() {
	const auto next = std::find_if(flips.begin(), flips.end(), [](const auto& f) { return !f->sent && !f->passed; });
	if (coming == nullptr && plan.look == 0 && next != flips.end()) {
		SendLocked(**next);
	}
}

void GamescopeDirect::Impl::RepeatLocked(int64_t time) {
	if (buffers.find(shown->buffer) != buffers.end()) { // (else the title has taken it back)
		broken = !CommitLocked(*shown, time, true) || broken;
		pacer.Flipped(std::max(time, MonotonicNs() + FlipPacer::kLead));
		repeats++;
	}
}

// Wakes the event thread for what the plan has next: the repeat that waits for a look at the display, or the last one, in
// time to show the picture once more if none has come by then.
void GamescopeDirect::Impl::ArmLocked() {
	const int64_t time = plan.look != 0 ? plan.look : plan.last != 0 ? plan.last - kDecide : 0;
	itimerspec    at {};
	at.it_value.tv_sec  = time / 1'000'000'000;
	at.it_value.tv_nsec = time % 1'000'000'000;
	(void)::timerfd_settime(timer_fd, TFD_TIMER_ABSTIME, &at, nullptr);
}

void GamescopeDirect::Impl::CancelLocked() {
	if (plan.look != 0 || plan.last != 0) {
		plan.look = plan.last = 0;
		ArmLocked();
	}
}

// The flip that was sent is on the screen once gamescope has given it to the display (its presented event) and the one
// before it is free: gamescope lets go of that right after the page flip, so the display's last vblank is the moment.
void GamescopeDirect::Impl::SettleLocked(int64_t now) {
	if (coming == nullptr || !coming->completed || (shown != nullptr && now < coming->told_ns + 50'000'000)) {
		return;
	}
	bool    exact = left_ns != 0 && now - left_ns < 10'000'000;
	int64_t at    = left_ns;
	if (!exact) {
		// There was no picture of ours before it (Kyty's Vulkan ones were), or it was in the same buffer: then it is the
		// first vblank since its flip (Run looks every millisecond). Gamescope's word for it can be a refresh too early.
		const int64_t flip = coming->asked_ns > coming->sent_ns ? coming->asked_ns + 300'000 : coming->sent_ns + 1'000'000;
		Libs::VideoOut::DisplayVblank::Controller::Vblank last;
		if (!coming->async && now < flip + 50'000'000 && screen.Last(&last)) {
			if (last.ns < flip) {
				return;
			}
			at    = last.ns;
			exact = true;
		} else {
			at = std::max(coming->told_ns, shown_ns + 1);
		}
	}
	const int64_t stay  = shown_ns != 0 ? at - shown_ns : 0;
	Flip&         f     = *std::exchange(coming, nullptr);
	shown               = &f;
	shown_ns            = at;
	left_ns             = 0;
	plan                = pacer.Appeared(at, f.ready_ns, f.hold_ns, Screen(f.varies), exact);
	lasts               = 2;
	if (stay > 0 && stay < 1'000'000'000) {
		stays.push_back(stay);
		waits.push_back(at - f.ready_ns);
	}
	if (f.listener != nullptr && f.timeline == 0 && exact) { // (else it is not known when it was done, or when it appeared)
		line.Appeared(at - f.ready_ns, refresh_ns, f.varies);
	}
	follows += pacer.Follows() ? 1u : 0u;
	if (trace != nullptr) {
		std::fprintf(trace, "%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%u\n", Ms(at), Ms(stay), Ms(f.ready_ns), Ms(f.asked_ns),
		             Ms(plan.repeat), Ms(plan.next), Ms(plan.last), Ms(pacer.Pace()), pacer.Follows() ? 1 : 0, exact ? 1 : 0,
		             f.listener != nullptr ? 1 : 0, f.buffer);
	}
	if (f.async || yielded) {
		plan.repeat = plan.look = plan.last = 0;
	} else if (plan.repeat != 0 && plan.look == 0) {
		RepeatLocked(plan.repeat);
	}
	ArmLocked();
	if (stays.size() >= kSummaryEvery) {
		SummaryLocked();
	}
}

// ---- the display's answers ------------------------------------------------------------------------------------------

void GamescopeDirect::Impl::Run() {
	KYTY_PROFILER_THREAD("DirectPresent");
	// A flip's event reaches the title from here; on the PS5 the kernel's flip interrupt handler runs at once.
	Common::Thread::RunAtTopClock("KYTY_UCLAMP");
	const auto ended = [this] { return wl_display_get_error(display) != 0 || xcb_connection_has_error(conn) != 0; };
	while (!stop.load() && !ended()) {
		while (wl_display_prepare_read(display) != 0) {
			if (wl_display_dispatch_pending(display) < 0) {
				break;
			}
		}
		if (ended()) {
			break; // (prepare_read fails on a broken connection, so nothing is left to cancel)
		}
		const bool unsent = wl_display_flush(display) < 0 && errno == EAGAIN;
		pollfd     fds[5] = {{wl_display_get_fd(display), static_cast<short>(unsent ? POLLIN | POLLOUT : POLLIN), 0},
		                     {release_fd, POLLIN, 0},
		                     {wake_fd, POLLIN, 0},
		                     {xcb_get_file_descriptor(conn), POLLIN, 0},
		                     {timer_fd, POLLIN, 0}};
		bool       look   = false; // for releases that no event tells
		bool       settle = false; // a flip gamescope has shown, whose predecessor is not free yet
		bool       first  = false; // ... or that has none: the display's next vblank shows it (SettleLocked)
		{
			std::lock_guard lock(mutex);
			look   = !release_events && std::any_of(flips.begin(), flips.end(), [](const auto& f) { return f->sent && !f->released; });
			settle = coming != nullptr && coming->completed;
			first  = settle && shown == nullptr;
		}
		const int ready = ::poll(fds, 5, look || first ? 1 : settle ? 50 : -1);
		if (ready > 0 && (fds[0].revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
			(void)wl_display_read_events(display);
		} else {
			wl_display_cancel_read(display);
		}
		(void)wl_display_dispatch_pending(display);
		eventfd_t count = 0;
		if (ready > 0 && (fds[2].revents & POLLIN) != 0) {
			(void)::eventfd_read(wake_fd, &count);
		}
		if (look || settle || (ready > 0 && (fds[1].revents & POLLIN) != 0)) {
			(void)::eventfd_read(release_fd, &count);
			OnReleases();
		}
		if (ready > 0 && (fds[4].revents & POLLIN) != 0) {
			(void)::read(timer_fd, &count, sizeof(count));
			OnTimer();
		}
		DropUnsent();
		WindowEvents();
		std::lock_guard lock(mutex);
		if (broken) {
			break;
		}
	}
	if (!stop.load()) {
		OnLost();
	}
}

void GamescopeDirect::Impl::WindowEvents() {
	while (xcb_generic_event_t* ev = xcb_poll_for_event(conn)) {
		if ((ev->response_type & 0x7fu) == XCB_CONFIGURE_NOTIFY) {
			const auto& e = *reinterpret_cast<const xcb_configure_notify_event_t*>(ev);
			if (e.window == main.window) {
				const uint32_t w     = e.width;
				const uint32_t h     = e.height;
				const uint32_t old_w = win_w.exchange(w);
				const uint32_t old_h = win_h.exchange(h);
				if (old_w != w || old_h != h) {
					std::fprintf(stderr, "direct present: window is %ux%u\n", w, h);
					std::lock_guard lock(callback_mutex);
					if (callbacks.resized) {
						callbacks.resized(w, h);
					}
				}
			}
		}
		std::free(ev);
	}
}

// `at_ns`: when gamescope expects the picture on the screen, a few milliseconds from now.
void GamescopeDirect::Impl::Complete(Flip* flip, int64_t at_ns, DirectCompleteMode mode) {
	// callback_mutex before mutex (same order as Leave): Leave cannot finish and let a listener die while a copy of it waits here.
	std::lock_guard cb_lock(callback_mutex);
	Told            told;
	bool            idle = false;
	{
		std::lock_guard lock(mutex);
		flip->completed = true;
		flip->told_ns   = at_ns;
		told            = {flip->token, flip->listener};
		idle            = flip->released;
		if (mode != DirectCompleteMode::Flip) {
			dropped++;
			coming = coming == flip ? nullptr : coming;
		}
		SettleLocked(MonotonicNs());
		if (idle) {
			if (shown == flip) { // (gone from the screen already)
				shown = nullptr;
				CancelLocked();
			}
			std::erase_if(flips, [flip](const auto& f) { return f.get() == flip; });
		}
		SendNextLocked();
		FlushLocked();
	}
	in_flight.fetch_sub(1);
	TellCompleted(told, mode == DirectCompleteMode::Flip ? msc.load() : 0, at_ns, mode);
	if (idle) {
		TellIdle(told);
	}
}

void GamescopeDirect::Impl::OnReleases() {
	std::lock_guard   cb_lock(callback_mutex);
	std::vector<Told> idle;
	{
		std::lock_guard lock(mutex);
		const int64_t   now = MonotonicNs();
		for (const auto& f: flips) {
			// (Removed and gone from `leaving` too: the display let go of it before.)
			const Buffer* b = Find(f->buffer);
			if (!f->sent || f->released || (b != nullptr && !Reached(drm, b->release.handle, f->point))) {
				continue;
			}
			f->released = true;
			if (f->completed) {
				idle.push_back({f->token, f->listener});
			}
			if (f.get() == shown) {
				Libs::VideoOut::DisplayVblank::Controller::Vblank last;
				const bool read = screen.Last(&last) && now - last.ns < 25'000'000;
				msc.store(read ? last.count : msc.load() + 1);
				// (The same buffer flipped again was free when that flip was sent, which says nothing.)
				const bool same = coming != nullptr && coming->buffer == f->buffer;
				left_ns         = same ? 0 : read ? last.ns : now - 500'000;
				shown           = nullptr;
				CancelLocked();
			} else if (f.get() == coming && f->completed) {
				coming = nullptr; // on the screen and off it before this was told
			}
		}
		SettleLocked(now);
		std::erase_if(flips, [](const auto& f) { return f->released && f->completed; });
		SendNextLocked();
		SweepLocked();
		FlushLocked();
	}
	for (const Told& told: idle) {
		TellIdle(told);
	}
}

void GamescopeDirect::Impl::OnTimer() {
	std::lock_guard lock(mutex);
	const int64_t   now = MonotonicNs();
	if (shown == nullptr || coming != nullptr) {
		return;
	}
	if (plan.look != 0 && now >= plan.look) {
		// The repeat, unless the display has refreshed since the picture appeared, or is about to: then that was it.
		plan.look               = 0;
		const auto    display   = Screen(shown->varies);
		const int64_t by_itself = shown_ns + display.longest;
		Libs::VideoOut::DisplayVblank::Controller::Vblank last;
		if (screen.Last(&last) && last.ns > shown_ns + 1'000'000) {
			plan = pacer.Again(plan, last.ns, display);
			others++;
		} else if (now > by_itself - FlipPacer::kLead) {
			plan = pacer.Again(plan, by_itself, display);
		} else {
			RepeatLocked(plan.repeat);
		}
		ArmLocked();
		SendNextLocked();
	} else if (plan.look == 0 && plan.last != 0 && now >= plan.last - kDecide) {
		// No picture has come: the one on the screen is shown once more, just before the refresh that could have been the next one's.
		RepeatLocked(plan.last);
		plan.last = --lasts > 0 ? plan.last + Screen(true).shortest : 0;
		ArmLocked();
	}
	FlushLocked();
}

// What is not sent any more: pictures with newer ones behind them (Present), and all that wait here once direct presentation is over, for they come through
// Vulkan then.
void GamescopeDirect::Impl::DropUnsent() {
	std::lock_guard   cb_lock(callback_mutex);
	std::vector<Told> unsent;
	{
		std::lock_guard lock(mutex);
		const bool      over = disabled.load();
		std::erase_if(flips, [&](const auto& f) {
			const bool goes = !f->sent && (f->passed || over);
			if (goes) {
				unsent.push_back({f->token, f->listener});
			}
			return goes;
		});
		if (over) {
			yielded = true;
			CancelLocked();
		} else if (unsent.empty()) {
			return;
		}
		dropped += static_cast<uint32_t>(unsent.size());
		SweepLocked();
	}
	in_flight.fetch_sub(static_cast<uint32_t>(unsent.size()));
	for (const Told& told: unsent) {
		TellCompleted(told, 0, 0, DirectCompleteMode::Skip);
		TellIdle(told);
	}
}

// VideoOut must never wait for an event that cannot come: every flip completes and every buffer is released here.
void GamescopeDirect::Impl::OnLost() {
	lost.store(true);
	std::lock_guard                    cb_lock(callback_mutex);
	std::vector<std::unique_ptr<Flip>> all;
	{
		std::lock_guard lock(mutex);
		all.swap(flips);
		shown = coming = nullptr;
		in_flight.store(0);
	}
	std::fprintf(stderr, "direct present: the connection to gamescope ended (Wayland error %d, X error %d), %zu flips released, "
	                     "presenting through Vulkan\n",
	             wl_display_get_error(display), xcb_connection_has_error(conn), all.size());
	for (const auto& f: all) {
		if (!f->completed) {
			TellCompleted({f->token, f->listener}, 0, 0, DirectCompleteMode::Lost);
		}
	}
	for (const auto& f: all) {
		TellIdle({f->token, f->listener});
	}
	if (callbacks.lost) {
		callbacks.lost();
	}
}

void GamescopeDirect::Impl::SummaryLocked() {
	std::sort(stays.begin(), stays.end());
	std::sort(waits.begin(), waits.end());
	const auto of = [](const std::vector<int64_t>& v, size_t percent) { return Ms(v[(v.size() - 1) * percent / 100]); };
	std::fprintf(stderr,
	             "direct present: %zu pictures shown by the display itself, %u dropped; each for %.1f %.1f %.1f ms (5, 50, 95%%), %.1f %.1f %.1f ms after "
	             "it was ready; %u repeats, %u refreshes others asked for, %u times the display followed; %u HUD pictures\n",
	             stays.size(), dropped, of(stays, 5), of(stays, 50), of(stays, 95), of(waits, 5), of(waits, 50), of(waits, 95), repeats, others,
	             follows, hud_commits);
	stays.clear();
	waits.clear();
	dropped = repeats = others = follows = hud_commits = 0;
	if (trace != nullptr) {
		std::fflush(trace);
	}
}

// ---- GamescopeDirect ------------------------------------------------------------------------------------------------

std::unique_ptr<GamescopeDirect> GamescopeDirect::Create(uint32_t window) {
	auto        impl = std::make_unique<Impl>();
	std::string missing;
	if (!impl->Connect(&missing)) {
		std::fprintf(stderr, "direct present: not through gamescope (%s)\n", missing.c_str());
		return nullptr;
	}
	impl->conn = xcb_connect(nullptr, nullptr);
	if (xcb_connection_has_error(impl->conn) != 0) {
		std::fprintf(stderr, "direct present: not through gamescope (no connection to the X server)\n");
		return nullptr;
	}
	const auto root     = xcb_setup_roots_iterator(xcb_get_setup(impl->conn)).data->root;
	const auto server   = Atom(impl->conn, "GAMESCOPE_XWAYLAND_SERVER_ID");
	auto*      property = xcb_get_property_reply(impl->conn, xcb_get_property(impl->conn, 0, root, server, XCB_ATOM_CARDINAL, 0, 1), nullptr);
	auto*      geometry = xcb_get_geometry_reply(impl->conn, xcb_get_geometry(impl->conn, window), nullptr);
	const bool found    = property != nullptr && xcb_get_property_value_length(property) == 4 && geometry != nullptr;
	if (found) {
		std::memcpy(&impl->server_id, xcb_get_property_value(property), 4);
		impl->win_w.store(geometry->width);
		impl->win_h.store(geometry->height);
	}
	std::free(property);
	std::free(geometry);
	if (!found) {
		std::fprintf(stderr, "direct present: not through gamescope (the window is not on one of its X servers)\n");
		return nullptr;
	}
	const uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
	xcb_change_window_attributes(impl->conn, window, XCB_CW_EVENT_MASK, &mask);
	impl->opacity = Atom(impl->conn, "_NET_WM_WINDOW_OPACITY");
	if (!impl->MakeSurface(impl->main, window)) {
		std::fprintf(stderr, "direct present: not through gamescope (no surface)\n");
		return nullptr;
	}
	const bool hud = impl->MakeHud();
	xcb_flush(impl->conn);
	wl_display_flush(impl->display);
	if (const char* path = std::getenv("KYTY_DIRECT_TRACE"); path != nullptr && path[0] != '\0') {
		if (impl->trace = std::fopen(path, "we"); impl->trace != nullptr) {
			std::fputs("at,stay,ready,asked,repeat,next,last,pace,follows,exact,own,buffer\n", impl->trace); // milliseconds of CLOCK_MONOTONIC
		}
	}
	Impl* raw    = impl.get();
	impl->thread = std::thread([raw] { raw->Run(); });
	std::string formats;
	for (const auto& f: kFormats) {
		if (std::find(impl->shown_formats.begin(), impl->shown_formats.end(), f.fourcc) != impl->shown_formats.end()) {
			formats += ' ';
			formats.append(reinterpret_cast<const char*>(&f.fourcc), 4);
		}
	}
	std::fprintf(stderr, "direct present: on, through gamescope (window 0x%x %ux%u;%s; %s)\n", window, impl->win_w.load(), impl->win_h.load(),
	             formats.c_str(), hud ? "the HUD has a display plane of its own" : "no HUD plane, overlays go through Vulkan");
	return std::unique_ptr<GamescopeDirect>(new GamescopeDirect(std::move(impl)));
}

void GamescopeDirect::SetCallbacks(DirectPresentCallbacks callbacks) {
	std::lock_guard lock(m_impl->callback_mutex);
	m_impl->callbacks = std::move(callbacks);
}

bool GamescopeDirect::Usable() const {
	return !m_impl->disabled.load() && !m_impl->lost.load();
}

void GamescopeDirect::Disable(const char* why) {
	if (!m_impl->disabled.exchange(true)) {
		std::fprintf(stderr, "direct present: off for this session (%s), presenting through Vulkan\n", why);
		HideHud();
		(void)::eventfd_write(m_impl->wake_fd, 1);
	}
}

uint8_t GamescopeDirect::FormatFor(uint64_t video_out_pixel_format) const {
	uint8_t code = 0;
	switch (video_out_pixel_format) {
		case 0x8000000000000000ull: code = kDirect888; break;                      // B8G8R8A8 sRGB
		case 0x8000000022000000ull: code = kDirect888 | kDirectRedFirst; break;    // R8G8B8A8 sRGB
		case 0x8100000000000000ull: code = kDirect101010; break;                   // A2R10G10B10
		case 0x8100000022000000ull: code = kDirect101010 | kDirectRedFirst; break; // A2B10G10R10
		default: return 0;
	}
	const auto& shown = m_impl->shown_formats;
	return std::find(shown.begin(), shown.end(), FormatOf(code)->fourcc) != shown.end() ? code : 0;
}

bool GamescopeDirect::WindowIs(uint32_t width, uint32_t height) const {
	return m_impl->win_w.load() == width && m_impl->win_h.load() == height;
}

uint32_t GamescopeDirect::AddBuffer(const DirectSurface& surface) {
	return m_impl->Add(surface);
}

void GamescopeDirect::RemoveBuffer(uint32_t buffer) {
	std::lock_guard lock(m_impl->mutex);
	m_impl->RemoveLocked(buffer);
}

uint32_t GamescopeDirect::AddTimeline(int syncobj) {
	auto&              d = *m_impl;
	drm_syncobj_handle take {};
	take.fd = syncobj;
	// (A descriptor of anything else would end the connection.)
	if (d.lost.load() || syncobj < 0 || Drm(d.drm, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &take) != 0) {
		return 0;
	}
	std::lock_guard lock(d.mutex);
	d.timelines.push_back({take.handle, wp_linux_drm_syncobj_manager_v1_import_timeline(d.sync, syncobj)});
	d.FlushLocked();
	return static_cast<uint32_t>(d.timelines.size());
}

void GamescopeDirect::Leave(Listener& listener) {
	static struct final: Listener {
		void Completed(uint64_t, DirectCompleteMode) override {}
		void Idle(uint64_t) override {}
	} nobody;
	std::lock_guard callback(m_impl->callback_mutex); // (waits for a call in progress)
	std::lock_guard lock(m_impl->mutex);
	for (const auto& f: m_impl->flips) {
		f->listener = f->listener == &listener ? &nobody : f->listener;
	}
}

bool GamescopeDirect::Present(const Picture& picture) {
	auto&           d = *m_impl;
	std::lock_guard lock(d.mutex);
	if (d.disabled.load() || d.lost.load() || d.broken || d.buffers.find(picture.buffer) == d.buffers.end() || // (OnLost takes the flips under the same lock)
	    picture.timeline > d.timelines.size()) {
		return false;
	}
	auto  flip     = std::make_unique<Impl::Flip>();
	auto& f        = *flip;
	const bool async = picture.async;
	f.owner        = &d;
	f.token        = picture.token;
	f.buffer       = picture.buffer;
	f.timeline     = picture.timeline;
	f.ready        = picture.point;
	f.hold_ns      = static_cast<int64_t>(picture.hold_ns);
	f.ready_ns     = MonotonicNs();
	f.varies       = picture.varies;
	f.async        = async;
	f.listener     = picture.listener;
	d.yielded      = false;
	d.flips.push_back(std::move(flip));
	const bool at_once = d.coming == nullptr && (d.plan.look == 0 || async);
	if (f.listener != nullptr && !at_once) {
		const auto waits = [](const auto& w) { return !w->sent && !w->passed && w->listener != nullptr; };
		if (std::count_if(d.flips.begin(), d.flips.end(), waits) > 2 || d.line.TooLong()) {
			(*std::find_if(d.flips.begin(), d.flips.end(), waits))->passed = true;
			(void)::eventfd_write(d.wake_fd, 1);
		}
	}
	// One that comes right after the last one appeared had waited for that: it is drawn into the buffer this set free.
	d.pacer.Arrived(f.ready_ns, f.ready_ns - d.shown_ns < 4'000'000);
	if (at_once) {
		d.SendLocked(f);
		d.FlushLocked();
	}
	if (d.broken || wl_display_get_error(d.display) != 0) {
		// This flip is the caller's; the event thread reports those before it.
		d.coming = d.coming == &f ? nullptr : d.coming;
		d.flips.pop_back();
		return false;
	}
	d.in_flight.fetch_add(1);
	return true;
}

void GamescopeDirect::Yield() {
	auto&           d = *m_impl;
	std::lock_guard lock(d.mutex);
	d.vulkan_ns = MonotonicNs();
	if (!std::exchange(d.yielded, true)) {
		d.CancelLocked();
		d.SendNextLocked();
		d.FlushLocked();
	}
}

uint64_t GamescopeDirect::LastMsc() const {
	return m_impl->msc.load();
}

uint32_t GamescopeDirect::InFlight() const {
	return m_impl->in_flight.load();
}

bool GamescopeDirect::HudUsable() const {
	return m_impl->hud.surface != nullptr && Usable();
}

bool GamescopeDirect::HudTakes(uint8_t format) const {
	const Format* f = (format & kDirectAlpha) != 0 ? FormatOf(format) : nullptr;
	return HudUsable() && f != nullptr &&
	       std::find(m_impl->shown_formats.begin(), m_impl->shown_formats.end(), f->fourcc) != m_impl->shown_formats.end();
}

uint32_t GamescopeDirect::AddHudBuffer(const DirectSurface& surface) {
	DirectSurface s = surface;
	s.depth         = s.depth != 0 ? static_cast<uint8_t>(s.depth | kDirectAlpha) : kHudRgba;
	return m_impl->Add(s);
}

void GamescopeDirect::RemoveHudBuffer(uint32_t buffer) {
	std::lock_guard lock(m_impl->mutex);
	if (m_impl->hud_queued == buffer) {
		m_impl->hud_queued = 0;
	}
	m_impl->RemoveLocked(buffer);
}

void GamescopeDirect::QueueHud(uint32_t buffer) {
	std::lock_guard lock(m_impl->mutex);
	m_impl->hud_queued = buffer;
}

void GamescopeDirect::FlushHud() {
	std::lock_guard lock(m_impl->mutex);
	if (m_impl->hud_queued != 0) {
		m_impl->CommitHudLocked(0);
		m_impl->FlushLocked();
	}
}

void GamescopeDirect::HideHud() {
	auto&           d = *m_impl;
	std::lock_guard lock(d.mutex);
	d.hud_queued = 0;
	if (std::exchange(d.hud_shown, false)) {
		const uint32_t hidden = 0;
		xcb_change_property(d.conn, XCB_PROP_MODE_REPLACE, d.hud.window, d.opacity, XCB_ATOM_CARDINAL, 32, 1, &hidden);
		xcb_flush(d.conn);
	}
}

bool GamescopeDirect::HudQueued() const {
	std::lock_guard lock(m_impl->mutex);
	return m_impl->hud_queued != 0;
}

bool GamescopeDirect::HudBufferFree(uint32_t buffer) const {
	const auto&     d = *m_impl;
	std::lock_guard lock(d.mutex);
	const auto      it = d.buffers.find(buffer);
	return it != d.buffers.end() && d.hud_queued != buffer &&
	       (it->second.point == 0 || Reached(d.drm, it->second.release.handle, it->second.point));
}

#else

// Built without wayland-client or xcb-shape.
struct GamescopeDirect::Impl {};

std::unique_ptr<GamescopeDirect> GamescopeDirect::Create(uint32_t /*window*/) {
	std::fprintf(stderr, "direct present: not through gamescope (not built in)\n");
	return nullptr;
}
void     GamescopeDirect::SetCallbacks(DirectPresentCallbacks /*callbacks*/) {}
bool     GamescopeDirect::Usable() const { return false; }
void     GamescopeDirect::Disable(const char* /*why*/) {}
uint8_t  GamescopeDirect::FormatFor(uint64_t /*video_out_pixel_format*/) const { return 0; }
bool     GamescopeDirect::WindowIs(uint32_t /*width*/, uint32_t /*height*/) const { return false; }
uint32_t GamescopeDirect::AddBuffer(const DirectSurface& /*surface*/) { return 0; }
void     GamescopeDirect::RemoveBuffer(uint32_t /*buffer*/) {}
bool     GamescopeDirect::Present(const Picture& /*picture*/) { return false; }
void     GamescopeDirect::Leave(Listener& /*listener*/) {}
uint32_t GamescopeDirect::AddTimeline(int /*syncobj*/) { return 0; }
void     GamescopeDirect::Yield() {}
uint64_t GamescopeDirect::LastMsc() const { return 0; }
uint32_t GamescopeDirect::InFlight() const { return 0; }
bool     GamescopeDirect::HudUsable() const { return false; }
bool     GamescopeDirect::HudTakes(uint8_t /*format*/) const { return false; }
uint32_t GamescopeDirect::AddHudBuffer(const DirectSurface& /*surface*/) { return 0; }
void     GamescopeDirect::RemoveHudBuffer(uint32_t /*buffer*/) {}
void     GamescopeDirect::QueueHud(uint32_t /*buffer*/) {}
void     GamescopeDirect::FlushHud() {}
void     GamescopeDirect::HideHud() {}
bool     GamescopeDirect::HudQueued() const { return false; }
bool     GamescopeDirect::HudBufferFree(uint32_t /*buffer*/) const { return false; }

#endif

GamescopeDirect::GamescopeDirect(std::unique_ptr<Impl> impl): m_impl(std::move(impl)) {}

GamescopeDirect::~GamescopeDirect() = default;

} // namespace Libs::Graphics
