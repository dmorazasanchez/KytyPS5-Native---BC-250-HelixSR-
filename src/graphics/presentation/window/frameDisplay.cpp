#include "graphics/presentation/window/frameDisplay.h"

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/presentation/window/directPresent.h"
#include "graphics/presentation/window/presenterFrames.h"

#include <algorithm>
#include <cstdio>
#include <unistd.h>
#include <utility>

namespace Libs::Graphics {

namespace {

// The display's name for a frame's pixels: that of the title's own buffers with the same ones.
uint64_t VideoOutFormat(vk::Format format) {
	switch (format) {
		case vk::Format::eB8G8R8A8Unorm: return 0x8000000000000000ull;
		case vk::Format::eR8G8B8A8Unorm: return 0x8000000022000000ull;
		case vk::Format::eA2R10G10B10UnormPack32: return 0x8100000000000000ull;
		case vk::Format::eA2B10G10R10UnormPack32: return 0x8100000022000000ull;
		default: return 0;
	}
}

uint64_t TokenOf(Presenter::Frame& frame) { // (the pool keeps its frames for as long as it is there)
	return reinterpret_cast<uintptr_t>(&frame);
}
Presenter::Frame& FrameOf(uint64_t token) {
	return *reinterpret_cast<Presenter::Frame*>(static_cast<uintptr_t>(token));
}

} // namespace

FrameDisplay::FrameDisplay(GraphicContext& graphics, CommandScheduler& scheduler, FramePool& frames, GamescopeDirect& display, std::function<void()> shown)
    : m_graphics(graphics), m_scheduler(scheduler), m_frames(frames), m_display(display), m_shown(std::move(shown)) {
	if (const int fd = m_scheduler.GetMasterSemaphore().Share(); fd >= 0) {
		m_timeline = m_display.AddTimeline(fd);
		::close(fd);
	}
	if (m_timeline == 0) {
		std::fprintf(stderr, "direct present: frame generation's pictures go through Vulkan (the display cannot wait for their GPU work)\n");
	}
	m_frames.SetDisplay(this);
}

FrameDisplay::~FrameDisplay() {
	m_display.Leave(*this);
	m_frames.SetDisplay(nullptr);
}

bool FrameDisplay::Takes(vk::Extent2D extent, vk::Format format) const {
	const uint64_t pixels = VideoOutFormat(format);
	return m_timeline != 0 && !m_failed.load(std::memory_order_relaxed) && pixels != 0 && CanMakeScanOutImages(m_graphics) && m_display.Usable() &&
	       m_display.FormatFor(pixels) != 0 && m_display.WindowIs(extent.width, extent.height);
}

bool FrameDisplay::Make(Presenter::Frame& frame, vk::Extent2D extent, vk::Format format, vk::ImageUsageFlags usage) {
	ScanOutImage made;
	uint32_t     buffer = 0;
	if (MakeScanOutImage(m_graphics, extent, format, usage, &made)) {
		if (DirectSurface surface = SurfaceOf(m_graphics, made, extent); surface.dmabuf_fd >= 0) {
			surface.depth = m_display.FormatFor(VideoOutFormat(format));
			buffer        = m_display.AddBuffer(surface);
			::close(surface.dmabuf_fd);
		}
	}
	if (buffer == 0) {
		FreeScanOutImage(m_graphics, &made);
		if (!m_failed.exchange(true)) {
			std::fprintf(stderr, "direct present: no %ux%u picture (format %d) that the display reads can be made, frame generation's go through Vulkan\n",
			             extent.width, extent.height, static_cast<int>(format));
		}
		return false;
	}
	frame.scan_out     = made;
	frame.display      = buffer;
	frame.image.image  = made.image;
	frame.image.format = format;
	frame.image.extent = vk::Extent3D {extent.width, extent.height, 1};
	frame.image.usage  = usage;
	frame.image.state  = {};
	return true;
}

void FrameDisplay::Forget(Presenter::Frame& frame) {
	m_display.RemoveBuffer(std::exchange(frame.display, 0)); // (gamescope has the memory for as long as it needs it)
}

bool FrameDisplay::Show(Presenter::Frame& frame, uint64_t tick, bool varies) {
	const bool done = m_scheduler.IsFree(tick);
	if (!done) {
		NativeGpu::ShadowYieldGfxRing(); // (the title's work on the same ring makes room for it, as for a swapchain image)
	}
	m_frames.Given(frame);
	{
		Common::LockGuard lock(m_mutex);
		m_answered = m_answered || !Owes();
		m_out.push_back({&frame, false});
		m_tick = std::max(m_tick, tick);
	}
	if (m_display.Present({.buffer   = frame.display,
	                       .token    = TokenOf(frame),
	                       .varies   = varies,
	                       .timeline = done ? 0 : m_timeline,
	                       .point    = done ? 0 : tick,
	                       .listener = this})) {
		return true;
	}
	if (Take(frame)) {
		m_frames.Returned(frame);
	}
	return false;
}

bool FrameDisplay::Take(Presenter::Frame& frame) {
	Common::LockGuard lock(m_mutex);
	const auto        it = std::ranges::find(m_out, &frame, &Out::frame);
	if (it == m_out.end()) {
		return false;
	}
	m_out.erase(it);
	m_answered = true;
	return true;
}

bool FrameDisplay::Owes() const {
	return m_out.size() > 1 || (m_out.size() == 1 && !m_out.front().shown);
}

void FrameDisplay::Completed(uint64_t token, DirectCompleteMode mode) {
	{
		Common::LockGuard lock(m_mutex);
		const auto        it = std::ranges::find_if(m_out, [&](const Out& o) { return o.frame == &FrameOf(token) && !o.shown; });
		if (it != m_out.end()) {
			it->shown  = true;
			m_answered = true;
		}
	}
	if (mode == DirectCompleteMode::Flip) {
		m_shown();
	}
}

void FrameDisplay::Idle(uint64_t token) {
	if (auto& frame = FrameOf(token); Take(frame)) {
		m_frames.Returned(frame);
	}
}

void FrameDisplay::Watch(double now) {
	{
		Common::LockGuard lock(m_mutex);
		if (std::exchange(m_answered, false) || !Owes() || !m_scheduler.IsFree(m_tick)) { // (it cannot show what the GPU still draws)
			m_heard = now;
		}
		if (now - m_heard < GamescopeDirect::kPatience) {
			return;
		}
	}
	m_display.Disable("the display stopped answering");
	m_display.Leave(*this); // (what it still says of them reaches nobody)
	std::vector<Out> out;
	{
		Common::LockGuard lock(m_mutex);
		out.swap(m_out);
	}
	for (const Out& o: out) {
		m_frames.Returned(*o.frame);
	}
}

} // namespace Libs::Graphics
